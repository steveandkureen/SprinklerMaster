#include "network.h"
#include "config_flash.h"
#include "dht22.h"
#include "history.h"
#include "lcd.h"
#include "lcd_display.h"
#include "zones.h"
#include "scheduler.h"
#include "ds3231.h"
#include "fault_tolerance.h"
#include "lwip/apps/httpd.h"
#include "lwip/stats.h"
#include "lwip/apps/mdns.h"
#include "lwip/apps/sntp.h"
#include "lwip/ip4_addr.h"
#include "pico/cyw43_arch.h"
#include "pico/flash.h"
#include "pico/time.h"
#include "pico/types.h"
#include "hardware/watchdog.h"
#include "dhserver.h"
#include <lwip/def.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>

char *ip4_addr = NULL;
static bool g_ap_mode = false;
static volatile bool g_reboot_pending = false;
static reboot_reason_t g_reboot_reason = REBOOT_NONE;

// Setup access point (used when no WiFi is configured or the saved network
// can't be reached at boot). WPA2 so neighbours can't take over the valves.
#define AP_SSID     "SprinklerSetup"
#define AP_PASSWORD "sprinkler"

static void request_reboot(reboot_reason_t reason) {
    if (!g_reboot_pending) {
        g_reboot_reason = reason;
        g_reboot_pending = true;
    }
}

// Helper: Find parameter value by name
static const char *find_param(int numParams, char *params[], char *values[], const char *name) {
    for (int i = 0; i < numParams; i++) {
        if (strcmp(params[i], name) == 0) {
            return values[i];
        }
    }
    return NULL;
}

// Helper: URL-decode `in` into `out` (size outsz). Decoding happens before
// any truncation, so an escaped character is never cut in half. Returns
// false if the decoded value didn't fit.
static bool decode_param(const char *in, char *out, size_t outsz) {
    size_t o = 0;
    while (*in) {
        char c;
        if (*in == '%' && isxdigit((unsigned char)in[1]) && isxdigit((unsigned char)in[2])) {
            char hex[3] = {in[1], in[2], 0};
            c = (char)strtol(hex, NULL, 16);
            in += 3;
        } else if (*in == '+') {
            c = ' ';
            in++;
        } else {
            c = *in++;
        }
        if (o + 1 >= outsz) {
            out[o] = '\0';
            return false;
        }
        out[o++] = c;
    }
    out[o] = '\0';
    return true;
}

// Helper: copy a name, dropping control characters (and truncating to fit)
static void sanitize_name(const char *in, char *out, size_t outsz) {
    size_t o = 0;
    for (; *in && o + 1 < outsz; in++) {
        if ((unsigned char)*in >= 0x20 && *in != 0x7F) {
            out[o++] = *in;
        }
    }
    out[o] = '\0';
}

// Helper: parse a whole decimal integer and range-check it
static bool parse_int(const char *str, long min, long max, long *out) {
    if (!str || !*str) {
        return false;
    }
    char *end;
    long v = strtol(str, &end, 10);
    if (*end != '\0' || v < min || v > max) {
        return false;
    }
    *out = v;
    return true;
}

// Helper: parse an optional integer parameter, using `def` when absent.
// Returns false if present but invalid.
static bool param_int(int numParams, char *params[], char *values[], const char *name,
                      long min, long max, long def, long *out) {
    const char *v = find_param(numParams, params, values, name);
    if (!v) {
        *out = def;
        return true;
    }
    return parse_int(v, min, max, out);
}

// Helper: write `in` as the inside of a JSON string (escapes " \ and
// control characters). Returns bytes written (always NUL-terminated).
static int json_escape(char *out, int outlen, const char *in) {
    int o = 0;
    if (outlen <= 0) {
        return 0;
    }
    for (; *in; in++) {
        unsigned char c = (unsigned char)*in;
        char tmp[8];
        const char *rep = NULL;
        if (c == '"') rep = "\\\"";
        else if (c == '\\') rep = "\\\\";
        else if (c < 0x20) { snprintf(tmp, sizeof(tmp), "\\u%04x", c); rep = tmp; }
        int need = rep ? (int)strlen(rep) : 1;
        if (o + need >= outlen) {
            break;
        }
        if (rep) {
            memcpy(out + o, rep, need);
        } else {
            out[o] = (char)c;
        }
        o += need;
    }
    out[o] = '\0';
    return o;
}

// Helper: write `in` escaped for HTML text. Returns bytes written.
static int html_escape(char *out, int outlen, const char *in) {
    int o = 0;
    if (outlen <= 0) {
        return 0;
    }
    for (; *in; in++) {
        const char *rep = NULL;
        switch (*in) {
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '&': rep = "&amp;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        }
        int need = rep ? (int)strlen(rep) : 1;
        if (o + need >= outlen) {
            break;
        }
        if (rep) {
            memcpy(out + o, rep, need);
        } else {
            out[o] = *in;
        }
        o += need;
    }
    out[o] = '\0';
    return o;
}

// ---------------------------------------------------------------------------
// WiFi health / reconnect
//
// The old code called cyw43_arch_wifi_connect_timeout_ms() which blocks for
// up to 30 s. With a single core (and a single watchdog feeder) that would
// trip the 8 s watchdog, so reconnection is now an asynchronous state machine
// driven from network_poll() on every main-loop iteration.
// ---------------------------------------------------------------------------

#define WIFI_CHECK_INTERVAL_MS     30000              // How often to check the link
#define WIFI_CONNECT_TIMEOUT_MS    30000              // Give up on one attempt after this
#define WIFI_SELF_HEAL_BASE_MS     (15UL * 60 * 1000) // Down this long -> reboot (doubles each time)
#define AP_FALLBACK_BASE_MS        (10UL * 60 * 1000) // AP fallback -> retry STA (doubles each time)
#define NET_REBOOT_MAX_DELAY_MS    (4UL * 60 * 60 * 1000) // Backoff cap
#define REBOOT_GUARD_MINUTES       15                 // Never reboot this close to a run

typedef enum {
    WIFI_STATE_IDLE = 0,     // Connected, or waiting for next check
    WIFI_STATE_CONNECTING,   // Async join in progress
} wifi_state_t;

static wifi_state_t g_wifi_state = WIFI_STATE_IDLE;
static uint32_t g_wifi_last_check_ms = 0;
static uint32_t g_wifi_connect_start_ms = 0;
static uint32_t g_wifi_down_since_ms = 0;   // 0 = link is up
static bool g_ap_fallback = false;          // AP mode because STA failed (creds exist)
static uint32_t g_ap_start_ms = 0;
static bool g_wifi_creds_changed = false;   // User saved new creds in AP mode
static bool g_mdns_started = false;
static bool g_reboot_deferred_logged = false;

// Diagnostics
static uint32_t g_wifi_disconnects = 0;
static uint32_t g_wifi_reconnects = 0;
static uint32_t g_link_up_since_ms = 0;

// Static IP string buffer (ip4addr_ntoa uses a shared static buffer)
static char g_ip_str[16] = "";

// Reboot delay for the n-th consecutive network-recovery reboot:
// base, 2x base, 4x base, ... capped at NET_REBOOT_MAX_DELAY_MS. With the
// router switched off for a long time this settles at one reboot every few
// hours instead of one every 10-15 minutes.
static uint32_t net_reboot_delay_ms(uint32_t base_ms) {
    uint32_t n = fault_tolerance_get_net_reboot_count();
    uint32_t delay = base_ms;
    while (n-- > 0 && delay < NET_REBOOT_MAX_DELAY_MS) {
        delay *= 2;
    }
    return delay > NET_REBOOT_MAX_DELAY_MS ? NET_REBOOT_MAX_DELAY_MS : delay;
}

// Check if WiFi is connected AND has an IP address
static bool wifi_is_connected(void) {
    return cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA) == CYW43_LINK_UP;
}

static void wifi_update_ip(void) {
    if (netif_default) {
        ip4addr_ntoa_r(netif_ip4_addr(netif_default), g_ip_str, sizeof(g_ip_str));
    } else {
        g_ip_str[0] = '\0';
    }
    ip4_addr = g_ip_str;
}

// Disable the CYW43 aggressive power-save mode. Power save is a well-known
// cause of Pico W WiFi drop-outs and missed packets; the extra power draw is
// a few tens of mW.
static void wifi_disable_power_save(void) {
    cyw43_wifi_pm(&cyw43_state, cyw43_pm_value(CYW43_NO_POWERSAVE_MODE, 20, 1, 1, 1));
}

// Called whenever the station link comes up (boot or reconnect)
static void wifi_link_came_up(void) {
    g_wifi_down_since_ms = 0;
    g_link_up_since_ms = to_ms_since_boot(get_absolute_time());
    g_reboot_deferred_logged = false;
    fault_tolerance_clear_net_reboot_count();  // Backoff starts over
    wifi_disable_power_save();
    wifi_update_ip();
}

// Start an asynchronous reconnect attempt
static void wifi_start_reconnect(uint32_t now_ms) {
    printf("Network: Attempting WiFi reconnection...\n");
    lcd_display_set_status("WiFi Reconnect");

    // Drop any half-open association first so the join starts clean
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);

    int err = cyw43_arch_wifi_connect_async(config_get_ssid(), config_get_password(),
                                            CYW43_AUTH_WPA2_AES_PSK);
    if (err) {
        printf("Network: Reconnect start failed (error %d)\n", err);
        g_wifi_state = WIFI_STATE_IDLE;
        return;
    }
    g_wifi_state = WIFI_STATE_CONNECTING;
    g_wifi_connect_start_ms = now_ms;
}

// Join the saved network at boot without blocking the watchdog: poll the
// driver and feed the (boot) watchdog until joined, failed or timed out.
static bool wifi_connect_boot(const char *ssid, const char *password) {
    int err = cyw43_arch_wifi_connect_async(ssid, password, CYW43_AUTH_WPA2_AES_PSK);
    if (err) {
        printf("Network: connect start failed (error %d)\n", err);
        return false;
    }

    uint32_t start_ms = to_ms_since_boot(get_absolute_time());
    int last_status = CYW43_LINK_DOWN;
    while ((to_ms_since_boot(get_absolute_time()) - start_ms) < WIFI_CONNECT_TIMEOUT_MS) {
        cyw43_arch_poll();
        watchdog_update();

        int status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        if (status != last_status) {
            printf("Network: link status %d\n", status);
            last_status = status;
        }
        if (status == CYW43_LINK_UP) {
            return true;
        }
        if (status == CYW43_LINK_NONET) {
            // Network not found yet (e.g. router still booting) - keep trying
            cyw43_arch_wifi_connect_async(ssid, password, CYW43_AUTH_WPA2_AES_PSK);
        } else if (status == CYW43_LINK_BADAUTH || status == CYW43_LINK_FAIL) {
            return false;
        }
        cyw43_arch_wait_for_work_until(make_timeout_time_ms(10));
    }
    return false;
}

static const char *cgi_handler_default(int index, int numParams, char *params[],
                                       char *value[]) {

    printf("cgi called\n");
    if (g_ap_mode) {
        return "/setup.html";
    }
    return "/dashboard.html";
}

static const char *cgi_handler_sensors(int index, int numParams, char *params[],
                                       char *value[]) {
    printf("sensors API called\n");
    return "/api/sensors.json";
}

static const char *cgi_handler_zones(int index, int numParams, char *params[],
                                     char *value[]) {
    printf("zones API called\n");
    return "/api/zones.json";
}

static const char *cgi_handler_zones_save(int index, int numParams, char *params[],
                                          char *value[]) {
    printf("zones save API called with %d params\n", numParams);

    // Parse zone parameters: z1n, z1e, z2n, z2e, etc.
    for (int zone_id = 1; zone_id <= 8; zone_id++) {
        char name_param[8], enabled_param[8];
        snprintf(name_param, sizeof(name_param), "z%dn", zone_id);
        snprintf(enabled_param, sizeof(enabled_param), "z%de", zone_id);

        const char *name_val = find_param(numParams, params, value, name_param);
        const char *enabled_val = find_param(numParams, params, value, enabled_param);

        if (name_val) {
            char raw_name[MAX_ZONE_NAME_LEN + 1];
            char decoded_name[MAX_ZONE_NAME_LEN + 1];
            decode_param(name_val, raw_name, sizeof(raw_name));  // truncates if too long
            sanitize_name(raw_name, decoded_name, sizeof(decoded_name));

            // Get current zone config to preserve GPIO pin
            const zone_config_t *current = config_get_zone(zone_id);
            uint8_t gpio_pin = current ? current->gpio_pin : 0;

            // Determine enabled state
            bool enabled = true;
            if (enabled_val) {
                enabled = (enabled_val[0] == '1' || enabled_val[0] == 't');
            }

            printf("Zone %d: name='%s', enabled=%d\n", zone_id, decoded_name, enabled);
            config_set_zone(zone_id, decoded_name, gpio_pin, enabled);
        }
    }

    // Save to flash
    if (config_save()) {
        printf("Zone config saved to flash\n");
        net_cmd_push(NET_CMD_CONFIG_RELOAD);
        return "/api/success.json";
    } else {
        printf("Failed to save zone config\n");
        return "/api/error.json";
    }
}

static const char *cgi_handler_schedules(int index, int numParams, char *params[],
                                         char *value[]) {
    printf("schedules API called\n");
    return "/api/schedules.json";
}

static const char *cgi_handler_schedules_save(int index, int numParams, char *params[],
                                              char *value[]) {
    printf("schedules save API called with %d params\n", numParams);

    // Parse schedule parameters: id, zone, type, days, hour, min, dur, en
    const char *id_val = find_param(numParams, params, value, "id");
    const char *zone_val = find_param(numParams, params, value, "zone");
    const char *type_val = find_param(numParams, params, value, "type");
    const char *days_val = find_param(numParams, params, value, "days");
    const char *hour_val = find_param(numParams, params, value, "hour");
    const char *min_val = find_param(numParams, params, value, "min");
    const char *dur_val = find_param(numParams, params, value, "dur");
    const char *en_val = find_param(numParams, params, value, "en");

    (void)zone_val; (void)type_val; (void)days_val; (void)hour_val;
    (void)min_val; (void)dur_val; (void)en_val;

    long schedule_id, zone, type, days, hour, minute, dur;
    if (!parse_int(id_val, 1, MAX_SCHEDULES, &schedule_id) ||
        !parse_int(zone_val, 1, MAX_ZONES, &zone) ||
        !param_int(numParams, params, value, "type", SCHEDULE_TYPE_PERMANENT, SCHEDULE_TYPE_MANUAL, SCHEDULE_TYPE_PERMANENT, &type) ||
        !param_int(numParams, params, value, "hour", 0, 23, 0, &hour) ||
        !param_int(numParams, params, value, "min", 0, 59, 0, &minute) ||
        !param_int(numParams, params, value, "dur", 1, 240, 10, &dur) ||
        !param_int(numParams, params, value, "days", 0, 255, 0, &days)) {
        printf("Schedule save: missing or out-of-range parameter\n");
        return "/api/error.json";
    }
    if (type == SCHEDULE_TYPE_PERMANENT && (days < 1 || days > 127)) {
        printf("Schedule save: weekly schedule needs at least one day\n");
        return "/api/error.json";
    }
    if (type == SCHEDULE_TYPE_INTERVAL && days < 1) {
        printf("Schedule save: interval must be at least 1 day\n");
        return "/api/error.json";
    }

    schedule_config_t sched = {0};
    sched.zone_id = (uint8_t)zone;
    sched.type = (uint8_t)type;
    sched.day_mask = (uint8_t)days;
    sched.hour = (uint8_t)hour;
    sched.minute = (uint8_t)minute;
    sched.duration_mins = (uint16_t)dur;
    sched.enabled = en_val ? (en_val[0] == '1' || en_val[0] == 't') : 1;

    // Keep the last-run date when editing, so an interval schedule keeps its
    // cadence and a weekly one that already ran today doesn't run again
    const schedule_config_t *existing = config_get_schedule((uint8_t)schedule_id);
    if (existing && existing->zone_id != 0) {
        sched.last_run_day = existing->last_run_day;
        sched.last_run_year = existing->last_run_year;
    }
    scheduler_mark_passed_today(sched.type, sched.hour, sched.minute,
                                &sched.last_run_day, &sched.last_run_year);

    printf("Schedule %d: zone=%d, type=%d, days=0x%02X, time=%02d:%02d, dur=%d, en=%d\n",
           (int)schedule_id, sched.zone_id, sched.type, sched.day_mask,
           sched.hour, sched.minute, sched.duration_mins, sched.enabled);

    config_set_schedule((uint8_t)schedule_id, &sched);

    if (config_save()) {
        printf("Schedule saved to flash\n");
        net_cmd_push(NET_CMD_CONFIG_RELOAD);
        return "/api/success.json";
    } else {
        printf("Failed to save schedule\n");
        return "/api/error.json";
    }
}

static const char *cgi_handler_schedule_delete(int index, int numParams, char *params[],
                                               char *value[]) {
    printf("schedule delete API called\n");

    const char *id_val = find_param(numParams, params, value, "id");
    if (!id_val) {
        return "/api/error.json";
    }

    int schedule_id = atoi(id_val);
    if (schedule_id < 1 || schedule_id > MAX_SCHEDULES) {
        return "/api/error.json";
    }

    config_clear_schedule(schedule_id);

    if (config_save()) {
        printf("Schedule %d deleted\n", schedule_id);
        net_cmd_push(NET_CMD_CONFIG_RELOAD);
        return "/api/success.json";
    }
    return "/api/error.json";
}

static const char *cgi_handler_zone_on(int index, int numParams, char *params[],
                                       char *value[]) {
    printf("zone on API called\n");

    const char *id_val = find_param(numParams, params, value, "id");
    const char *dur_val = find_param(numParams, params, value, "dur");
    if (!id_val) {
        return "/api/error.json";
    }

    (void)dur_val;
    long zone_id, duration;
    if (!parse_int(id_val, 1, MAX_ZONES, &zone_id) ||
        !param_int(numParams, params, value, "dur", 1, 240, 10, &duration)) {
        printf("Zone on: invalid zone or duration\n");
        return "/api/error.json";
    }
    const zone_config_t *zc = config_get_zone((uint8_t)zone_id);
    if (!zc || !zc->enabled) {
        printf("Zone on: zone %ld is disabled\n", zone_id);
        return "/api/error.json";
    }

    net_cmd_push(NET_MAKE_ZONE_ON(zone_id, duration));
    printf("Zone %ld start command sent (%ld minutes)\n", zone_id, duration);
    return "/api/success.json";
}

static const char *cgi_handler_zone_off(int index, int numParams, char *params[],
                                        char *value[]) {
    printf("zone off API called\n");

    net_cmd_push(NET_CMD_ZONE_OFF);
    printf("Zone stop command sent\n");
    return "/api/success.json";
}

static const char *cgi_handler_zone_status(int index, int numParams, char *params[],
                                           char *value[]) {
    return "/api/zone_status.json";
}

static const char *cgi_handler_diag(int index, int numParams, char *params[],
                                    char *value[]) {
    return "/api/diag.json";
}

static const char *cgi_handler_time(int index, int numParams, char *params[],
                                    char *value[]) {
    return "/api/time.json";
}

static const char *cgi_handler_programs(int index, int numParams, char *params[],
                                        char *value[]) {
    printf("programs API called\n");
    return "/api/programs.json";
}

static const char *cgi_handler_programs_save(int index, int numParams, char *params[],
                                             char *value[]) {
    printf("programs save API called with %d params\n", numParams);

    const char *id_val = find_param(numParams, params, value, "id");
    const char *name_val = find_param(numParams, params, value, "name");
    const char *en_val = find_param(numParams, params, value, "en");
    const char *type_val = find_param(numParams, params, value, "type");
    const char *days_val = find_param(numParams, params, value, "days");
    const char *hour_val = find_param(numParams, params, value, "hour");
    const char *min_val = find_param(numParams, params, value, "min");

    if (!id_val) {
        printf("Missing program id\n");
        return "/api/error.json";
    }

    (void)type_val; (void)days_val; (void)hour_val; (void)min_val;
    long program_id, type, days, hour, minute;
    if (!parse_int(id_val, 1, MAX_PROGRAMS, &program_id) ||
        !param_int(numParams, params, value, "type", SCHEDULE_TYPE_PERMANENT, SCHEDULE_TYPE_MANUAL, SCHEDULE_TYPE_PERMANENT, &type) ||
        !param_int(numParams, params, value, "hour", 0, 23, 0, &hour) ||
        !param_int(numParams, params, value, "min", 0, 59, 0, &minute) ||
        !param_int(numParams, params, value, "days", 0, 255, 0, &days)) {
        printf("Program save: missing or out-of-range parameter\n");
        return "/api/error.json";
    }
    if (type == SCHEDULE_TYPE_INTERVAL && days < 1) {
        printf("Program save: interval must be at least 1 day\n");
        return "/api/error.json";
    }
    if (type == SCHEDULE_TYPE_PERMANENT && days > 127) {
        printf("Program save: invalid day mask\n");
        return "/api/error.json";
    }

    program_config_t prog = {0};

    if (name_val) {
        char raw_name[MAX_PROGRAM_NAME_LEN + 1];
        decode_param(name_val, raw_name, sizeof(raw_name));  // truncates if too long
        sanitize_name(raw_name, prog.name, sizeof(prog.name));
    }
    if (prog.name[0] == '\0') {
        // An empty name hides the program from the UI; give it one
        snprintf(prog.name, sizeof(prog.name), "Program %ld", program_id);
    }

    prog.enabled = en_val ? (en_val[0] == '1' || en_val[0] == 't') : 1;
    prog.type = (uint8_t)type;
    prog.day_mask = (uint8_t)days;
    prog.hour = (uint8_t)hour;
    prog.minute = (uint8_t)minute;

    // Parse steps: s1z/s1d through s8z/s8d
    prog.step_count = 0;
    for (int s = 1; s <= MAX_PROGRAM_STEPS; s++) {
        char zone_param[8], dur_param[8];
        snprintf(zone_param, sizeof(zone_param), "s%dz", s);
        snprintf(dur_param, sizeof(dur_param), "s%dd", s);

        const char *sz = find_param(numParams, params, value, zone_param);
        const char *sd = find_param(numParams, params, value, dur_param);

        if (sz && sd) {
            long zone_id, dur;
            if (!parse_int(sz, 1, MAX_ZONES, &zone_id) || !parse_int(sd, 1, 240, &dur)) {
                printf("Program save: step %d has an invalid zone or duration\n", s);
                return "/api/error.json";
            }
            prog.steps[prog.step_count].zone_id = (uint8_t)zone_id;
            prog.steps[prog.step_count].duration_mins = (uint16_t)dur;
            prog.step_count++;
        }
    }

    // Preserve last_run from existing config
    const program_config_t *existing = config_get_program((uint8_t)program_id);
    if (existing) {
        prog.last_run_day = existing->last_run_day;
        prog.last_run_year = existing->last_run_year;
    }
    scheduler_mark_passed_today(prog.type, prog.hour, prog.minute,
                                &prog.last_run_day, &prog.last_run_year);

    printf("Program %d: name='%s', type=%d, days=%d, time=%02d:%02d, steps=%d, en=%d\n",
           (int)program_id, prog.name, prog.type, prog.day_mask,
           prog.hour, prog.minute, prog.step_count, prog.enabled);

    config_set_program((uint8_t)program_id, &prog);

    if (config_save()) {
        printf("Program saved to flash\n");
        net_cmd_push(NET_CMD_CONFIG_RELOAD);
        return "/api/success.json";
    }
    return "/api/error.json";
}

static const char *cgi_handler_programs_delete(int index, int numParams, char *params[],
                                               char *value[]) {
    printf("program delete API called\n");

    const char *id_val = find_param(numParams, params, value, "id");
    if (!id_val) {
        return "/api/error.json";
    }

    int program_id = atoi(id_val);
    if (program_id < 1 || program_id > MAX_PROGRAMS) {
        return "/api/error.json";
    }

    config_clear_program(program_id);

    if (config_save()) {
        printf("Program %d deleted\n", program_id);
        net_cmd_push(NET_CMD_CONFIG_RELOAD);
        return "/api/success.json";
    }
    return "/api/error.json";
}

static const char *cgi_handler_programs_run(int index, int numParams, char *params[],
                                            char *value[]) {
    printf("program run API called\n");

    const char *id_val = find_param(numParams, params, value, "id");
    if (!id_val) {
        return "/api/error.json";
    }

    int program_id = atoi(id_val);
    if (program_id < 1 || program_id > MAX_PROGRAMS) {
        return "/api/error.json";
    }

    net_cmd_push(NET_MAKE_PROGRAM_RUN(program_id));
    printf("Program %d run command sent\n", program_id);
    return "/api/success.json";
}

static const char *cgi_handler_wifi_save(int index, int numParams, char *params[],
                                         char *value[]) {
    printf("wifi save API called\n");

    const char *ssid_val = find_param(numParams, params, value, "ssid");
    const char *pass_val = find_param(numParams, params, value, "pass");

    if (!ssid_val || ssid_val[0] == '\0') {
        printf("WiFi save: missing SSID\n");
        return "/api/error.json";
    }

    char decoded_ssid[MAX_SSID_LEN + 1];
    if (!decode_param(ssid_val, decoded_ssid, sizeof(decoded_ssid)) || decoded_ssid[0] == '\0') {
        printf("WiFi save: SSID empty or longer than %d characters\n", MAX_SSID_LEN);
        return "/api/error.json";
    }

    char decoded_pass[MAX_PASSWORD_LEN + 1];
    decoded_pass[0] = '\0';
    if (pass_val && !decode_param(pass_val, decoded_pass, sizeof(decoded_pass))) {
        printf("WiFi save: password longer than %d characters\n", MAX_PASSWORD_LEN);
        return "/api/error.json";
    }
    // WPA2 passwords are 8-63 characters (or 64 hex digits). Anything else
    // can never connect and would leave the unit stuck in setup mode.
    size_t plen = strlen(decoded_pass);
    if (plen > 0 && plen < 8) {
        printf("WiFi save: password too short for WPA2\n");
        return "/api/error.json";
    }

    printf("WiFi save: SSID='%s'\n", decoded_ssid);
    config_set_wifi(decoded_ssid, decoded_pass);

    g_wifi_creds_changed = true;

    if (config_save()) {
        printf("WiFi credentials saved to flash\n");
        return "/api/success.json";
    }
    printf("Failed to save WiFi credentials\n");
    return "/api/error.json";
}

static const char *cgi_handler_wifi_clear(int index, int numParams, char *params[],
                                           char *value[]) {
    printf("wifi clear API called\n");
    config_set_wifi("", "");
    g_wifi_creds_changed = true;
    if (config_save()) {
        printf("WiFi credentials cleared\n");
        return "/api/success.json";
    }
    return "/api/error.json";
}

static const char *cgi_handler_timezone_save(int index, int numParams, char *params[],
                                              char *value[]) {
    printf("timezone save API called\n");

    const char *tz_val = find_param(numParams, params, value, "tz");
    if (!tz_val || tz_val[0] == '\0') {
        return "/api/error.json";
    }

    char decoded_tz[MAX_TIMEZONE_LEN + 1];
    if (!decode_param(tz_val, decoded_tz, sizeof(decoded_tz))) {
        return "/api/error.json";
    }
    for (const char *c = decoded_tz; *c; c++) {
        if (*c <= 0x20 || *c >= 0x7F) {  // POSIX TZ strings are printable, no spaces
            printf("Timezone save: invalid character\n");
            return "/api/error.json";
        }
    }

    printf("Timezone: '%s'\n", decoded_tz);
    config_set_timezone(decoded_tz);

    if (config_save()) {
        // Apply immediately
        setenv("TZ", decoded_tz, 1);
        tzset();
        printf("Timezone saved and applied\n");
        return "/api/success.json";
    }
    return "/api/error.json";
}

static const char *cgi_handler_wifi_reboot(int index, int numParams, char *params[],
                                            char *value[]) {
    printf("wifi reboot API called — rebooting soon\n");
    request_reboot(REBOOT_WEB_UI);
    return "/api/success.json";
}

static tCGI cgi_handlers[] = {{"/", cgi_handler_default},
                              {"/index.html", cgi_handler_default},
                              {"/api/sensors", cgi_handler_sensors},
                              {"/api/zones", cgi_handler_zones},
                              {"/api/zones/save", cgi_handler_zones_save},
                              {"/api/zones/on", cgi_handler_zone_on},
                              {"/api/zones/off", cgi_handler_zone_off},
                              {"/api/zones/status", cgi_handler_zone_status},
                              {"/api/schedules", cgi_handler_schedules},
                              {"/api/schedules/save", cgi_handler_schedules_save},
                              {"/api/schedules/delete", cgi_handler_schedule_delete},
                              {"/api/time", cgi_handler_time},
                              {"/api/programs", cgi_handler_programs},
                              {"/api/programs/save", cgi_handler_programs_save},
                              {"/api/programs/delete", cgi_handler_programs_delete},
                              {"/api/programs/run", cgi_handler_programs_run},
                              {"/api/wifi/save", cgi_handler_wifi_save},
                              {"/api/wifi/clear", cgi_handler_wifi_clear},
                              {"/api/wifi/reboot", cgi_handler_wifi_reboot},
                              {"/api/timezone/save", cgi_handler_timezone_save},
                              {"/api/diag", cgi_handler_diag}};

// SSI tags - indices: 0=ip4_addr, 1=temp, 2=hum, 3=upd, 4-27=zone data, 28=scheds, 29=activez
static const char *ssi_tags[] = {
    "ip4_addr", "temp", "hum", "upd",
    // Zone 1-8: name, pin, enabled (3 tags per zone = 24 tags)
    "z1name", "z1pin", "z1en",
    "z2name", "z2pin", "z2en",
    "z3name", "z3pin", "z3en",
    "z4name", "z4pin", "z4en",
    "z5name", "z5pin", "z5en",
    "z6name", "z6pin", "z6en",
    "z7name", "z7pin", "z7en",
    "z8name", "z8pin", "z8en",
    // Schedules (outputs full JSON array)
    "scheds",
    // Active zone
    "activez",
    // Remaining minutes for active zone
    "remain",
    // Server time (from NTP)
    "stime",
    // DS3231 RTC time (UTC)
    "rtctime",
    // Programs (full JSON array)
    "progs",
    // Active program ID
    "prgact",
    // Current program step
    "prgstep",
    // Total program steps
    "prgsteps",
    // DS3231 battery status (true/false)
    "battok",
    // Current WiFi SSID from flash config
    "wfssid",
    // Current timezone (POSIX TZ string)
    "tz",
    // Watering history JSON array
    "hist",
    // Freeze protection active (true/false)
    "freeze",
    // Health / diagnostics JSON object
    "diag"
};

// Append formatted text to an SSI buffer without ever running past its end
#define SSI_APPEND(...) do { \
        if (remaining > 1) { \
            int _n = snprintf(p, remaining, __VA_ARGS__); \
            if (_n < 0) _n = 0; \
            if (_n >= remaining) _n = remaining - 1; \
            p += _n; remaining -= _n; \
        } \
    } while (0)

// Health / diagnostics JSON (for /api/diag and the Settings page)
static int diag_json(char *insert, int insertlen) {
    char *p = insert;
    int remaining = insertlen;
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    uint64_t uptime_s = time_us_64() / 1000000ULL;

    int32_t rssi = 0;
    bool sta_up = !g_ap_mode && wifi_is_connected();
    if (sta_up) {
        cyw43_wifi_get_rssi(&cyw43_state, &rssi);
    }
    char reason[48];
    json_escape(reason, sizeof(reason), fault_tolerance_reset_reason_str());

    int temp10 = (int)(fault_tolerance_chip_temp_c() * 10.0f);
    int max10 = (int)(fault_tolerance_max_chip_temp_c() * 10.0f);

    SSI_APPEND("{\"uptimeS\":%llu,\"resetReason\":\"%s\",\"bootCount\":%lu,"
               "\"watchdogResets\":%lu,\"hangsSincePowerOn\":%lu,\"lastHangStage\":\"%s\",",
               (unsigned long long)uptime_s, reason,
               (unsigned long)config_get_boot_count(),
               (unsigned long)config_get_watchdog_reset_count(),
               (unsigned long)fault_tolerance_hangs_since_power_on(),
               fault_tolerance_stage_str(fault_tolerance_last_hang_stage()));
    SSI_APPEND("\"chipTempC\":%d.%d,\"maxChipTempC\":%d.%d,\"stackFreeMinB\":%lu,",
               temp10 / 10, abs(temp10 % 10), max10 / 10, abs(max10 % 10),
               (unsigned long)fault_tolerance_stack_free_min());
    SSI_APPEND("\"wifi\":{\"apMode\":%s,\"connected\":%s,\"rssi\":%ld,\"disconnects\":%lu,"
               "\"reconnects\":%lu,\"linkUpS\":%lu,\"downS\":%lu,\"netRebootCount\":%lu},",
               g_ap_mode ? "true" : "false", sta_up ? "true" : "false", (long)rssi,
               (unsigned long)g_wifi_disconnects, (unsigned long)g_wifi_reconnects,
               (unsigned long)(g_link_up_since_ms ? (now_ms - g_link_up_since_ms) / 1000 : 0),
               (unsigned long)(g_wifi_down_since_ms ? (now_ms - g_wifi_down_since_ms) / 1000 : 0),
               (unsigned long)fault_tolerance_get_net_reboot_count());
#if MEM_STATS && MEMP_STATS
    SSI_APPEND("\"lwip\":{\"memUsed\":%lu,\"memMax\":%lu,\"memAvail\":%lu,\"memErr\":%lu,"
               "\"tcpPcbErr\":%lu,\"pbufPoolErr\":%lu},",
               (unsigned long)lwip_stats.mem.used, (unsigned long)lwip_stats.mem.max,
               (unsigned long)lwip_stats.mem.avail, (unsigned long)lwip_stats.mem.err,
               (unsigned long)lwip_stats.memp[MEMP_TCP_PCB]->err,
               (unsigned long)lwip_stats.memp[MEMP_PBUF_POOL]->err);
#endif
    SSI_APPEND("\"rtcAvailable\":%s,\"timeValid\":%s,\"sensorOk\":%s,\"queuedRuns\":%d}",
               ds3231_is_available() ? "true" : "false",
               time(NULL) >= 1000000000 ? "true" : "false",
               g_sensor_data.valid ? "true" : "false",
               scheduler_queued_count());
    return (int)(p - insert);
}

// SSI handler
static u16_t ssi_handler(int index, char *insert, int insertlen) {
    size_t printed = 0;

    switch (index) {
    case 0: // ip4_addr
        printed = snprintf(insert, insertlen, "%s", ip4_addr);
        break;
    case 1: // temp - temperature in Fahrenheit
        printed = snprintf(insert, insertlen, "%d", g_sensor_data.temperature_f);
        break;
    case 2: // hum - humidity percentage
        printed = snprintf(insert, insertlen, "%d", g_sensor_data.humidity);
        break;
    case 3: // upd - time since last update
    {
        if (!g_sensor_data.valid) {
            printed = snprintf(insert, insertlen, "No data");
        } else {
            uint32_t now_ms = to_ms_since_boot(get_absolute_time());
            uint32_t elapsed_s = (now_ms - g_sensor_data.last_read_ms) / 1000;
            if (elapsed_s < 60) {
                printed = snprintf(insert, insertlen, "%lu seconds ago", elapsed_s);
            } else {
                printed = snprintf(insert, insertlen, "%lu minutes ago", elapsed_s / 60);
            }
        }
    } break;
    case 28: // scheds - output full schedules JSON array
    {
        char *p = insert;
        int remaining = insertlen;

        SSI_APPEND("[");

        bool first = true;
        for (int i = 1; i <= MAX_SCHEDULES && remaining > 150; i++) {
            const schedule_config_t *sched = config_get_schedule(i);
            if (sched && sched->zone_id > 0) {
                SSI_APPEND("%s{\"id\":%d,\"zone\":%d,\"type\":%d,\"days\":%d,\"hour\":%d,\"minute\":%d,\"duration\":%d,\"enabled\":%s,\"lastDay\":%d,\"lastYear\":%d}",
                             first ? "" : ",",
                             i, sched->zone_id, sched->type, sched->day_mask,
                             sched->hour, sched->minute, sched->duration_mins,
                             sched->enabled ? "true" : "false",
                             sched->last_run_day, sched->last_run_year);
                first = false;
            }
        }

        SSI_APPEND("]");
        printed = p - insert;
    } break;
    case 29: // activez - currently active zone
        printed = snprintf(insert, insertlen, "%d", zones_get_active());
        break;
    case 30: // remain - remaining minutes for active zone
    {
        scheduler_status_t status = scheduler_get_status();
        printed = snprintf(insert, insertlen, "%d", status.remaining_mins);
    } break;
    case 31: // stime - server time from NTP
    {
        time_t now = time(NULL);
        struct tm tm_buf;
        struct tm *tm_info = localtime_r(&now, &tm_buf);
        if (tm_info && now > 1000000000) {  // Valid time (after year 2001)
            printed = snprintf(insert, insertlen, "%04d-%02d-%02d %02d:%02d:%02d",
                               tm_info->tm_year + 1900, tm_info->tm_mon + 1, tm_info->tm_mday,
                               tm_info->tm_hour, tm_info->tm_min, tm_info->tm_sec);
        } else {
            printed = snprintf(insert, insertlen, "Syncing...");
        }
    } break;
    case 32: // rtctime - DS3231 RTC time (UTC)
        printed = ds3231_get_time_str(insert, insertlen);
        break;
    case 33: // progs - output full programs JSON array
    {
        char *p = insert;
        int remaining = insertlen;

        SSI_APPEND("[");

        bool first_prog = true;
        for (int i = 1; i <= MAX_PROGRAMS && remaining > 300; i++) {
            const program_config_t *prog = config_get_program(i);
            if (prog && prog->name[0] != '\0') {
                char esc_name[MAX_PROGRAM_NAME_LEN * 6 + 1];
                json_escape(esc_name, sizeof(esc_name), prog->name);
                SSI_APPEND("%s{\"id\":%d,\"name\":\"%s\",\"enabled\":%s,\"type\":%d,\"days\":%d,\"hour\":%d,\"minute\":%d,\"stepCount\":%d,\"lastDay\":%d,\"lastYear\":%d,\"steps\":[",
                             first_prog ? "" : ",",
                             i, esc_name, prog->enabled ? "true" : "false",
                             prog->type, prog->day_mask, prog->hour, prog->minute,
                             prog->step_count, prog->last_run_day, prog->last_run_year);

                for (int s = 0; s < prog->step_count && s < MAX_PROGRAM_STEPS; s++) {
                    SSI_APPEND("%s{\"zone\":%d,\"duration\":%d}",
                               s > 0 ? "," : "",
                               prog->steps[s].zone_id, prog->steps[s].duration_mins);
                }

                SSI_APPEND("]}");
                first_prog = false;
            }
        }

        SSI_APPEND("]");
        printed = p - insert;
    } break;
    case 34: // prgact - active program ID
    {
        scheduler_status_t status = scheduler_get_status();
        printed = snprintf(insert, insertlen, "%d", status.active_program_id);
    } break;
    case 35: // prgstep - current program step
    {
        scheduler_status_t status = scheduler_get_status();
        printed = snprintf(insert, insertlen, "%d", status.program_step);
    } break;
    case 36: // prgsteps - total program steps
    {
        scheduler_status_t status = scheduler_get_status();
        printed = snprintf(insert, insertlen, "%d", status.program_total_steps);
    } break;
    case 37: // battok - DS3231 battery status
        printed = snprintf(insert, insertlen, "%s", ds3231_battery_ok() ? "true" : "false");
        break;
    case 38: // wfssid - current WiFi SSID (shown in an HTML page)
        printed = html_escape(insert, insertlen, config_get_ssid());
        break;
    case 39: // tz - current timezone (shown in an HTML page)
        printed = html_escape(insert, insertlen, config_get_timezone());
        break;
    case 40: // hist - watering history JSON array
        printed = history_get_json(insert, insertlen);
        break;
    case 41: // freeze - freeze protection active
        printed = snprintf(insert, insertlen, "%s", scheduler_is_freeze_active() ? "true" : "false");
        break;
    case 42: // diag - health JSON object
        printed = diag_json(insert, insertlen);
        break;
    default:
        // Zone data: indices 4-27 (8 zones * 3 fields each)
        if (index >= 4 && index < 28) {
            int zone_index = (index - 4) / 3;  // 0-7
            int field = (index - 4) % 3;        // 0=name, 1=pin, 2=enabled
            const zone_config_t *zone = config_get_zone(zone_index + 1);
            if (zone) {
                switch (field) {
                case 0: // name (inside a JSON string in zones.json)
                    printed = json_escape(insert, insertlen, zone->name);
                    break;
                case 1: // pin
                    printed = snprintf(insert, insertlen, "%d", zone->gpio_pin);
                    break;
                case 2: // enabled
                    printed = snprintf(insert, insertlen, "%s", zone->enabled ? "true" : "false");
                    break;
                }
            }
        }
        break;
    }

    // snprintf returns the length it *wanted* to write. If output was
    // truncated, returning that would make httpd send bytes past the end of
    // the insert buffer. Clamp to what is actually in the buffer.
    if ((int)printed < 0) {
        printed = 0;
    } else if (insertlen > 0 && printed >= (size_t)insertlen) {
        printed = (size_t)insertlen - 1;
    }
    return (u16_t)printed;
}

// DHCP server entries for AP mode (pool of assignable IPs: 192.168.4.2 - 192.168.4.5)
#define AP_ADDR_0 192
#define AP_ADDR_1 168
#define AP_ADDR_2 4
#define AP_ADDR_3 1
#define NUM_DHCP_ENTRIES 4

static dhcp_entry_t dhcp_entries[NUM_DHCP_ENTRIES] = {
    {{0}, {AP_ADDR_0, AP_ADDR_1, AP_ADDR_2, 2}, {255, 255, 255, 0}, 24 * 60 * 60},
    {{0}, {AP_ADDR_0, AP_ADDR_1, AP_ADDR_2, 3}, {255, 255, 255, 0}, 24 * 60 * 60},
    {{0}, {AP_ADDR_0, AP_ADDR_1, AP_ADDR_2, 4}, {255, 255, 255, 0}, 24 * 60 * 60},
    {{0}, {AP_ADDR_0, AP_ADDR_1, AP_ADDR_2, 5}, {255, 255, 255, 0}, 24 * 60 * 60},
};

static dhcp_config_t dhcp_config = {
    .addr = {AP_ADDR_0, AP_ADDR_1, AP_ADDR_2, AP_ADDR_3},
    .port = 67,
    .dns = {AP_ADDR_0, AP_ADDR_1, AP_ADDR_2, AP_ADDR_3},
    .domain = "sprinkler",
    .num_entry = NUM_DHCP_ENTRIES,
    .entries = dhcp_entries,
};

// Initialize AP mode for WiFi setup
static bool network_init_ap(void) {
    printf("Network: Starting AP setup mode\n");
    lcd_display_set_status("AP Setup Mode");
    g_ap_mode = true;

    // Start the setup AP (WPA2)
    cyw43_arch_enable_ap_mode(AP_SSID, AP_PASSWORD, CYW43_AUTH_WPA2_AES_PSK);
    printf("Network: AP '%s' started (password '%s')\n", AP_SSID, AP_PASSWORD);

    // Set static IP on the AP interface
    struct netif *n = &cyw43_state.netif[CYW43_ITF_AP];
    ip4_addr_t ip, mask, gw;
    IP4_ADDR(&ip,   AP_ADDR_0, AP_ADDR_1, AP_ADDR_2, AP_ADDR_3);
    IP4_ADDR(&mask,  255, 255, 255, 0);
    IP4_ADDR(&gw,   AP_ADDR_0, AP_ADDR_1, AP_ADDR_2, AP_ADDR_3);
    netif_set_addr(n, &ip, &mask, &gw);
    netif_set_up(n);
    netif_set_default(n);

    ip4_addr = "192.168.4.1";
    g_ap_start_ms = to_ms_since_boot(get_absolute_time());

    // Start DHCP server
    err_t err = dhserv_init(&dhcp_config);
    if (err != ERR_OK) {
        printf("Network: DHCP server failed to start (err %d)\n", err);
    } else {
        printf("Network: DHCP server started\n");
    }

    // Start HTTP server with CGI handlers
    printf("Network: Starting HTTP server (AP mode)...\n");
    httpd_init();
    http_set_cgi_handlers(cgi_handlers, LWIP_ARRAYSIZE(cgi_handlers));
    http_set_ssi_handler(ssi_handler, ssi_tags, LWIP_ARRAYSIZE(ssi_tags));
    printf("Network: HTTP server running on 192.168.4.1:80\n");

    lcd_display_set_ip("192.168.4.1");
    lcd_display_startup_complete();
    return true;
}

// Initialize all network services
bool network_init(void) {
    // Initialize the Wi-Fi chip
    printf("Network: Initializing WiFi chip...\n");
    lcd_display_set_status("Init WiFi chip");
    if (cyw43_arch_init()) {
        printf("Network: Wi-Fi chip init failed\n");
        lcd_display_set_status("WiFi Failed");
        return false;
    }

    // Check flash for WiFi credentials
    const char *ssid = config_get_ssid();
    if (ssid[0] == '\0') {
        printf("Network: No WiFi credentials saved\n");
        g_ap_fallback = false;
        return network_init_ap();
    }

    const char *password = config_get_password();
    printf("Network: Connecting to %s...\n", ssid);
    lcd_display_set_status("Connecting WiFi");

    // Enable wifi station mode
    cyw43_arch_enable_sta_mode();

    // Connect to WiFi — fall back to AP setup mode on failure
    if (!wifi_connect_boot(ssid, password)) {
        printf("Network: Failed to connect to WiFi, falling back to AP setup mode\n");
        printf("Network: Will reboot and retry '%s' in %lu minutes\n",
               ssid, (unsigned long)(net_reboot_delay_ms(AP_FALLBACK_BASE_MS) / 60000));
        g_ap_fallback = true;
        lcd_display_set_status("WiFi Failed");
        cyw43_arch_deinit();
        if (cyw43_arch_init()) {
            printf("Network: Wi-Fi chip re-init failed\n");
            return false;
        }
        return network_init_ap();
    }

    printf("Network: Connected!\n");
    wifi_link_came_up();
    printf("Network: IP address %s\n", ip4_addr);
    lcd_display_set_ip(ip4_addr);

    // Initialize NTP
    printf("Network: Starting NTP...\n");
    const char* tz = config_get_timezone();
    printf("Network: Timezone = %s\n", tz);
    setenv("TZ", tz, 1);
    tzset();
    sntp_setoperatingmode(SNTP_OPMODE_POLL);
    sntp_setservername(0, "pool.ntp.org");
    sntp_setservername(1, "time.google.com");
    sntp_init();
    printf("Network: NTP started\n");

    // Initialize HTTP server (in polling mode, this just sets up handlers)
    printf("Network: Starting HTTP server...\n");
    httpd_init();
    http_set_cgi_handlers(cgi_handlers, LWIP_ARRAYSIZE(cgi_handlers));
    http_set_ssi_handler(ssi_handler, ssi_tags, LWIP_ARRAYSIZE(ssi_tags));
    printf("Network: HTTP server running on port 80\n");

    // Initialize mDNS responder (sprinkler.local)
    mdns_resp_init();
    mdns_resp_add_netif(netif_default, "sprinkler");
    g_mdns_started = true;
    printf("Network: mDNS responder started (sprinkler.local)\n");

    printf("Network: Initialization complete\n");
    lcd_display_startup_complete();
    return true;
}

// WiFi health check / reconnect state machine. Never blocks.
void network_poll(void) {
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    // AP fallback: we have saved credentials but couldn't join at boot (for
    // example the router was still booting after a power cut). Reboot later
    // to retry the saved network, backing off each time, unless the user has
    // just entered new credentials (they'll use the Reboot button then).
    if (g_ap_mode) {
        if (g_ap_fallback && !g_wifi_creds_changed &&
            (now_ms - g_ap_start_ms) >= net_reboot_delay_ms(AP_FALLBACK_BASE_MS)) {
            if (scheduler_run_expected_within(REBOOT_GUARD_MINUTES)) {
                if (!g_reboot_deferred_logged) {
                    printf("Network: AP retry reboot deferred (watering running or due soon)\n");
                    g_reboot_deferred_logged = true;
                }
            } else {
                printf("Network: AP fallback timeout, rebooting to retry WiFi '%s'\n",
                       config_get_ssid());
                request_reboot(REBOOT_AP_RETRY);
            }
        }
        return;
    }

    if (g_wifi_state == WIFI_STATE_CONNECTING) {
        int status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        if (status == CYW43_LINK_UP) {
            g_wifi_state = WIFI_STATE_IDLE;
            g_wifi_reconnects++;
            wifi_link_came_up();
            printf("Network: WiFi reconnected! IP address %s\n", ip4_addr);
            if (g_mdns_started && netif_default) {
                // Re-announce sprinkler.local with the (possibly new) address
                mdns_resp_netif_settings_changed(netif_default);
            }
            lcd_display_set_ip(ip4_addr);
            lcd_display_startup_complete();
        } else if (status == CYW43_LINK_FAIL || status == CYW43_LINK_NONET ||
                   status == CYW43_LINK_BADAUTH ||
                   (now_ms - g_wifi_connect_start_ms) >= WIFI_CONNECT_TIMEOUT_MS) {
            printf("Network: WiFi reconnection failed (status %d)\n", status);
            g_wifi_state = WIFI_STATE_IDLE;
            g_wifi_last_check_ms = now_ms;  // Wait a full interval before retrying
        }
    } else if ((now_ms - g_wifi_last_check_ms) >= WIFI_CHECK_INTERVAL_MS) {
        g_wifi_last_check_ms = now_ms;
        if (wifi_is_connected()) {
            g_wifi_down_since_ms = 0;
        } else {
            if (g_wifi_down_since_ms == 0) {
                g_wifi_down_since_ms = now_ms ? now_ms : 1;
                g_wifi_disconnects++;
                g_link_up_since_ms = 0;
            }
            printf("Network: WiFi disconnected, attempting reconnection\n");
            wifi_start_reconnect(now_ms);
        }
    }

    // Self-heal: if WiFi has been down for a long time despite reconnect
    // attempts, the WiFi chip/driver may be wedged (more likely when the box
    // is very hot). A clean reboot fully resets it. The wait doubles after
    // each such reboot (up to 4 h), and it never reboots while watering or
    // shortly before a run; schedules keep running from the RTC meanwhile.
    if (g_wifi_down_since_ms != 0 &&
        (now_ms - g_wifi_down_since_ms) >= net_reboot_delay_ms(WIFI_SELF_HEAL_BASE_MS)) {
        if (scheduler_run_expected_within(REBOOT_GUARD_MINUTES)) {
            if (!g_reboot_deferred_logged) {
                printf("Network: self-heal reboot deferred (watering running or due soon)\n");
                g_reboot_deferred_logged = true;
            }
        } else {
            printf("Network: WiFi down for %lu s, rebooting to recover\n",
                   (unsigned long)((now_ms - g_wifi_down_since_ms) / 1000));
            request_reboot(REBOOT_WIFI_SELF_HEAL);
        }
    }
}

// Returns true if device is in AP setup mode
bool network_is_ap_mode(void) {
    return g_ap_mode;
}

// Returns true if a reboot has been requested
bool network_reboot_pending(void) {
    return g_reboot_pending;
}

reboot_reason_t network_reboot_reason(void) {
    return g_reboot_reason;
}

void network_request_reboot(void) {
    request_reboot(REBOOT_WEB_UI);
}
