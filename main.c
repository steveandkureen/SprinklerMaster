#include "lcd.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "hardware/watchdog.h"
#include "src/config_flash.h"
#include "src/dht22.h"
#include "src/fault_tolerance.h"
#include "src/network.h"
#include "src/scheduler.h"
#include "src/zones.h"
#include "src/lcd_display.h"
#include "src/ds3231.h"
#include "src/history.h"
#include <pico/types.h>
#include <stdio.h>

// ---------------------------------------------------------------------------
// Single-core super loop.
//
// Everything (WiFi/lwIP, web server, scheduler, sensors, LCD, flash writes)
// runs on core 0. This avoids the cross-core problems the dual-core version
// had:
//   * The CYW43 driver and lwIP were initialised on core 0 but polled from
//     core 1. The WiFi chip's host-wake GPIO interrupt is per-core, so after
//     the first interrupt it was re-armed on the wrong core and WiFi fell
//     back to slow timer polling.
//   * Both cores fed the single hardware watchdog, so if either core hung
//     (lwIP assert/panic, stuck I2C transfer, WiFi driver wedge) the other
//     kept the watchdog happy and the unit stayed half-dead until someone
//     power-cycled it. Now there is exactly one place that feeds it.
//   * Flash writes from web requests had to lock out the other core.
// ---------------------------------------------------------------------------

// Polling intervals (in milliseconds)
#define SENSOR_POLL_INTERVAL_MS    3000
#define SCHEDULER_POLL_INTERVAL_MS 5000
#define LCD_POLL_INTERVAL_MS       1000
#define ZONE_CHECK_INTERVAL_MS     1000
#define MEMORY_LOG_INTERVAL_MS     60000
#define LED_POLL_INTERVAL_MS       1000

// Shared command queue instance (web handlers write, main loop reads)
net_cmd_queue_t g_cmd_queue = {0};

// Polling function for sensor reads
static void sensor_poll(void) {
    if (!dht_read()) {
        printf("Sensor: Read failed\n");
    }
}

// Process commands queued by the web (CGI) handlers
static void process_web_commands(void) {
    uint32_t cmd;
    while (net_cmd_pop(&cmd)) {
        uint32_t cmd_type = cmd & NET_CMD_MASK;

        switch (cmd_type) {
        case NET_CMD_CONFIG_RELOAD:
            printf("CMD: Config reload requested\n");
            scheduler_init();
            break;
        case NET_CMD_ZONE_ON: {
            uint8_t zone_id = NET_CMD_ZONE_ID(cmd);
            uint16_t duration = NET_CMD_DURATION(cmd);
            printf("CMD: Zone %d on for %d mins\n", zone_id, duration);
            scheduler_manual_run(zone_id, duration);
            break;
        }
        case NET_CMD_ZONE_OFF:
            printf("CMD: Zone off requested\n");
            scheduler_stop_current();
            break;
        case NET_CMD_PROGRAM_RUN: {
            uint8_t program_id = NET_CMD_ZONE_ID(cmd);
            printf("CMD: Program %d run requested\n", program_id);
            scheduler_run_program(program_id);
            break;
        }
        default:
            printf("CMD: Unknown command 0x%08lX\n", (unsigned long)cmd);
            break;
        }
    }
}

int main() {
    // Valves off and watchdog running before anything that can hang or take
    // time. From here on a hang anywhere - including during boot - resets
    // the board instead of leaving it dead until someone power-cycles it.
    fault_tolerance_zones_off_early();
    fault_tolerance_start_boot_watchdog();
    fault_tolerance_set_stage(STAGE_BOOT);

    stdio_init_all();

    // Give USB serial a moment to connect (so boot messages can be seen)
    sleep_ms(2000);

    printf("\n=== SprinklerMaster Starting (Single Core) ===\n");

    // Initialize configuration from flash storage
    config_init();

    // Initialize zone GPIO pins (configured pins, all off)
    zones_init();

    // Work out why we restarted; record watchdog hangs right away
    bool save_boot_stats = fault_tolerance_init();

    // Watering history (kept across soft reboots)
    history_init();

    // Initialize LCD (optional - detected automatically)
    lcd_init();
    lcd_display_init();

    // Initialize DHT sensor
    dht_init();

    // Initialize DS3231 RTC (sets system clock from battery-backed RTC)
    if (ds3231_init()) {
        printf("RTC: System clock set from DS3231\n");
    } else {
        printf("RTC: DS3231 time not available, will wait for NTP\n");
    }
    watchdog_update();

    // Initialize network (WiFi, NTP, HTTP server). Feeds the watchdog while
    // it waits for the WiFi join.
    fault_tolerance_set_stage(STAGE_BOOT_NETWORK);
    printf("Initializing network...\n");
    if (!network_init()) {
        printf("ERROR: Network initialization failed!\n");
        lcd_display_set_status("Network Failed");
    }
    watchdog_update();

    // Boot statistics are normally written lazily with the next config save;
    // only an unexpected (watchdog) reset is recorded immediately.
    if (save_boot_stats) {
        fault_tolerance_save_boot_stats();
    }

    // Initialize scheduler
    scheduler_init();

    // Switch from the long boot timeout to the normal main-loop timeout
    fault_tolerance_enable_watchdog();
    printf("Main loop starting\n");

    // Timing variables
    uint32_t last_sensor_ms = 0;
    uint32_t last_scheduler_ms = 0;
    uint32_t last_lcd_ms = 0;
    uint32_t last_zone_ms = 0;
    uint32_t last_memory_ms = 0;
    uint32_t last_led_ms = 0;
    bool led_state = false;

    while (true) {
        // Service WiFi chip + lwIP (HTTP, DHCP, NTP, mDNS)
        fault_tolerance_set_stage(STAGE_CYW43_POLL);
        cyw43_arch_poll();

        uint32_t now_ms = to_ms_since_boot(get_absolute_time());

        // Handle commands queued by web handlers
        fault_tolerance_set_stage(STAGE_WEB_COMMANDS);
        process_web_commands();

        // WiFi health / non-blocking reconnect state machine
        fault_tolerance_set_stage(STAGE_NETWORK_POLL);
        network_poll();

        // Sensor read (3 seconds)
        if ((now_ms - last_sensor_ms) >= SENSOR_POLL_INTERVAL_MS) {
            last_sensor_ms = now_ms;
            fault_tolerance_set_stage(STAGE_SENSOR);
            sensor_poll();
        }

        // Scheduler check (5 seconds). The scheduler itself refuses to run
        // schedules until the clock is valid (from the DS3231 or NTP), so it
        // is safe to run even in AP fallback mode.
        if ((now_ms - last_scheduler_ms) >= SCHEDULER_POLL_INTERVAL_MS) {
            last_scheduler_ms = now_ms;
            fault_tolerance_set_stage(STAGE_SCHEDULER);
            scheduler_poll();
        }

        // LCD display update (1 second) - no-op if no LCD is attached
        if ((now_ms - last_lcd_ms) >= LCD_POLL_INTERVAL_MS) {
            last_lcd_ms = now_ms;
            fault_tolerance_set_stage(STAGE_LCD);
            lcd_display_poll();
        }

        // Zone safety timeout check (1 second)
        if ((now_ms - last_zone_ms) >= ZONE_CHECK_INTERVAL_MS) {
            last_zone_ms = now_ms;
            fault_tolerance_set_stage(STAGE_ZONE_SAFETY);
            fault_tolerance_check_zone_timeout();
        }

        // Health logging (60 seconds)
        if ((now_ms - last_memory_ms) >= MEMORY_LOG_INTERVAL_MS) {
            last_memory_ms = now_ms;
            fault_tolerance_set_stage(STAGE_HOUSEKEEPING);
            fault_tolerance_log_memory_stats();
        }

        // Heartbeat LED (1 second)
        if ((now_ms - last_led_ms) >= LED_POLL_INTERVAL_MS) {
            last_led_ms = now_ms;
            led_state = !led_state;
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, led_state);
        }

        // Reboot requested (web UI, or network self-heal)
        if (network_reboot_pending()) {
            fault_tolerance_reboot(network_reboot_reason());
        }

        // The ONLY place the watchdog is fed in normal operation. If anything
        // above hangs, the board resets itself within WATCHDOG_TIMEOUT_MS.
        fault_tolerance_set_stage(STAGE_IDLE);
        watchdog_update();

        // Sleep until the WiFi chip has work for us, or 1ms, whichever is first
        cyw43_arch_wait_for_work_until(make_timeout_time_ms(1));
    }

    return 0;
}
