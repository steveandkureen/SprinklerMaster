#ifndef FAULT_TOLERANCE_H
#define FAULT_TOLERANCE_H

#include <stdint.h>
#include <stdbool.h>

// Timeout constants
#define WATCHDOG_TIMEOUT_MS 8000                    // Main-loop hardware watchdog
#define BOOT_WATCHDOG_TIMEOUT_MS 16000              // During boot (max ~16.7 s on RP2350)
#define MAX_ZONE_RUNTIME_MS (4UL * 60 * 60 * 1000)  // 4 hours max zone on time
#define NTP_SYNC_TIMEOUT_MS (5UL * 60 * 1000)       // 5 minutes to wait for NTP

// Why the board last started
typedef enum {
    RESET_POWER_ON = 0,     // Power applied
    RESET_BROWNOUT,         // Supply voltage dipped
    RESET_WATCHDOG_HANG,    // Something hung and the watchdog fired
    RESET_PLANNED,          // Deliberate reboot (see reboot_reason_t)
    RESET_OTHER,            // Reset pin, debugger, picotool, ...
} reset_reason_t;

// Why a planned reboot was requested
typedef enum {
    REBOOT_NONE = 0,
    REBOOT_WEB_UI,          // "Reboot" button / WiFi settings change
    REBOOT_WIFI_SELF_HEAL,  // WiFi down too long
    REBOOT_AP_RETRY,        // Retry saved WiFi after AP fallback
} reboot_reason_t;

// Main-loop stage markers. The current stage is kept in a watchdog scratch
// register so that after a watchdog reset we can report where it hung.
typedef enum {
    STAGE_BOOT = 1,
    STAGE_BOOT_NETWORK,
    STAGE_CYW43_POLL,
    STAGE_WEB_COMMANDS,
    STAGE_NETWORK_POLL,
    STAGE_SENSOR,
    STAGE_SCHEDULER,
    STAGE_LCD,
    STAGE_ZONE_SAFETY,
    STAGE_HOUSEKEEPING,
    STAGE_IDLE,
    STAGE_FLASH_WRITE,
} loop_stage_t;

// Drive all default zone pins low. Call first thing in main(), before
// anything that can take time, so valves are off as early as possible.
void fault_tolerance_zones_off_early(void);

// Start the watchdog with the long boot timeout. Call right after
// fault_tolerance_zones_off_early(). Boot code must call watchdog_update()
// in any loop that can take more than a few seconds.
void fault_tolerance_start_boot_watchdog(void);

// Determine reset reason (reads scratch registers). Call after config_init()
// and zones_init(). Returns true if the boot stats should be saved now.
bool fault_tolerance_init(void);

// Check if the system was reset by watchdog
// Returns true if last reset was caused by a watchdog timeout (a hang)
bool was_watchdog_reset(void);

// Check zone safety timeout - call periodically from main loop (~1 second)
void fault_tolerance_check_zone_timeout(void);

// Save boot statistics to flash
void fault_tolerance_save_boot_stats(void);

// Switch to the normal main-loop watchdog timeout
void fault_tolerance_enable_watchdog(void);

// Record the current main-loop stage (cheap: one register write)
void fault_tolerance_set_stage(loop_stage_t stage);

// Reboot now via the watchdog, recording the reason. Turns zones off first.
void fault_tolerance_reboot(reboot_reason_t reason) __attribute__((noreturn));

// Network reboot backoff counter (survives watchdog reboots, cleared at power-on)
uint32_t fault_tolerance_get_net_reboot_count(void);
void fault_tolerance_clear_net_reboot_count(void);

// Diagnostics
reset_reason_t fault_tolerance_reset_reason(void);
const char *fault_tolerance_reset_reason_str(void);
const char *fault_tolerance_stage_str(uint32_t stage);
uint32_t fault_tolerance_last_hang_stage(void);   // 0 if none since power-on
uint32_t fault_tolerance_hangs_since_power_on(void);
float fault_tolerance_chip_temp_c(void);
float fault_tolerance_max_chip_temp_c(void);
uint32_t fault_tolerance_stack_free_min(void);    // Lowest free stack seen (bytes)

// Periodic housekeeping: log memory/lwIP stats and chip temperature
void fault_tolerance_log_memory_stats(void);

#endif // FAULT_TOLERANCE_H
