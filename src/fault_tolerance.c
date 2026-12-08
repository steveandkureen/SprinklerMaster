#include "fault_tolerance.h"
#include "config_flash.h"
#include "zones.h"
#include "hardware/adc.h"
#include "hardware/gpio.h"
#include "hardware/structs/powman.h"
#include "hardware/watchdog.h"
#include "lwip/stats.h"
#include "pico/platform/sections.h"
#include "pico/time.h"
#include <stdio.h>

// ---------------------------------------------------------------------------
// Watchdog scratch registers survive a watchdog reset but are cleared at
// power-on. The SDK uses scratch[4..7]; 0..3 are ours.
//   scratch[0]  planned-reboot marker: (PLANNED_MAGIC << 16) | reboot_reason_t
//   scratch[1]  consecutive network-recovery reboots (backoff counter)
//   scratch[2]  ~scratch[1] (integrity check)
//   scratch[3]  current main-loop stage (where we were if the watchdog fires)
// ---------------------------------------------------------------------------
#define SCRATCH_PLANNED   0
#define SCRATCH_NETCOUNT  1
#define SCRATCH_NETCHECK  2
#define SCRATCH_STAGE     3
#define PLANNED_MAGIC     0x5EB0u

// Hang information kept in RAM that is not cleared at startup, so it
// survives watchdog resets (but not power loss).
#define RETAINED_MAGIC 0x48414E47u  // "HANG"
typedef struct {
    uint32_t magic;
    uint32_t last_hang_stage;
    uint32_t hangs_since_power_on;
    uint32_t check;                 // ~(magic ^ stage ^ hangs)
} retained_faults_t;

static retained_faults_t __uninitialized_ram(g_retained);

static uint32_t retained_check(const retained_faults_t *r) {
    return ~(r->magic ^ r->last_hang_stage ^ r->hangs_since_power_on);
}

// Zone start time for safety timeout
static uint32_t zone_start_time_ms = 0;
static bool zone_safety_active = false;
static uint8_t zone_safety_zone = 0;  // Zone the timer is tracking

static bool watchdog_caused_reset = false;
static reset_reason_t g_reset_reason = RESET_OTHER;
static reboot_reason_t g_planned_reason = REBOOT_NONE;

static float g_max_chip_temp_c = -100.0f;
static bool g_adc_ready = false;

// Linker symbols for stack high-water measurement
extern uint32_t __StackLimit;
extern uint32_t __StackTop;
#define STACK_PAINT 0xC0FFEE55u

static const uint8_t early_zone_pins[] = {
    ZONE_1_PIN, ZONE_2_PIN, ZONE_3_PIN, ZONE_4_PIN,
    ZONE_5_PIN, ZONE_6_PIN, ZONE_7_PIN, ZONE_8_PIN,
};

void fault_tolerance_zones_off_early(void) {
    // RP2350 erratum E9: a pad that was driven high can sit at ~2 V after a
    // reset until it is driven again. Drive the zone pins low immediately.
    for (unsigned i = 0; i < sizeof(early_zone_pins); i++) {
        gpio_init(early_zone_pins[i]);
        gpio_put(early_zone_pins[i], 0);
        gpio_set_dir(early_zone_pins[i], GPIO_OUT);
    }
}

// Fill unused stack (and the unused core-1 stack area below it) with a
// pattern so the maximum depth reached can be measured later.
static void paint_stack(void) {
    uint32_t *p = &__StackLimit;
    uint32_t sp;
    __asm volatile("mov %0, sp" : "=r"(sp));
    uint32_t *end = (uint32_t *)(sp - 256);
    while (p < end) {
        *p++ = STACK_PAINT;
    }
}

// Reset-cause registers, captured before the boot watchdog is started.
// watchdog_enable() rewrites the SDK marker in scratch[4] and we set the
// stage in scratch[3] right after, so they must be read first.
static uint32_t g_boot_wd_reason;
static uint32_t g_boot_scratch_planned;
static uint32_t g_boot_scratch_stage;
static uint32_t g_boot_scratch_sdk;
static uint32_t g_boot_chip_reset;
#define SDK_WATCHDOG_ENABLE_MAGIC 0x6ab73121u  // written by watchdog_enable()

void fault_tolerance_start_boot_watchdog(void) {
    g_boot_wd_reason = watchdog_hw->reason;
    g_boot_scratch_planned = watchdog_hw->scratch[SCRATCH_PLANNED];
    g_boot_scratch_stage = watchdog_hw->scratch[SCRATCH_STAGE];
    g_boot_scratch_sdk = watchdog_hw->scratch[4];
    g_boot_chip_reset = powman_hw->chip_reset;
    watchdog_hw->scratch[SCRATCH_PLANNED] = 0;

    paint_stack();
    // The scratch registers are read in fault_tolerance_init(); enabling the
    // watchdog doesn't touch scratch[0..3].
    watchdog_enable(BOOT_WATCHDOG_TIMEOUT_MS, true);
}

const char *fault_tolerance_stage_str(uint32_t stage) {
    switch (stage) {
    case STAGE_BOOT:          return "boot";
    case STAGE_BOOT_NETWORK:  return "boot-network";
    case STAGE_CYW43_POLL:    return "wifi-driver";
    case STAGE_WEB_COMMANDS:  return "web-commands";
    case STAGE_NETWORK_POLL:  return "network-poll";
    case STAGE_SENSOR:        return "sensor";
    case STAGE_SCHEDULER:     return "scheduler";
    case STAGE_LCD:           return "lcd";
    case STAGE_ZONE_SAFETY:   return "zone-safety";
    case STAGE_HOUSEKEEPING:  return "housekeeping";
    case STAGE_IDLE:          return "idle";
    case STAGE_FLASH_WRITE:   return "flash-write";
    case 0:                   return "none";
    default:                  return "unknown";
    }
}

static const char *reboot_reason_str(reboot_reason_t r) {
    switch (r) {
    case REBOOT_WEB_UI:         return "web UI";
    case REBOOT_WIFI_SELF_HEAL: return "WiFi self-heal";
    case REBOOT_AP_RETRY:       return "AP fallback retry";
    default:                    return "unknown";
    }
}

bool fault_tolerance_init(void) {
    uint32_t planned = g_boot_scratch_planned;
    uint32_t stage = g_boot_scratch_stage;

    // Only count resets from a watchdog *we* armed (the SDK marker was in
    // scratch[4] at reset). A reboot through the boot ROM - picotool load or
    // reboot, USB BOOTSEL - also uses the watchdog but leaves its own marker.
    bool by_watchdog = g_boot_wd_reason != 0 &&
                       g_boot_scratch_sdk == SDK_WATCHDOG_ENABLE_MAGIC;
    bool intentional = by_watchdog && (planned >> 16) == PLANNED_MAGIC;
    uint32_t chip_reset = g_boot_chip_reset;

    if (intentional) {
        g_reset_reason = RESET_PLANNED;
        g_planned_reason = (reboot_reason_t)(planned & 0xFFFF);
    } else if (by_watchdog) {
        g_reset_reason = RESET_WATCHDOG_HANG;
    } else if (g_boot_wd_reason != 0) {
        // Boot ROM reboot (picotool, BOOTSEL). POWMAN's power-on flag is
        // still set from the last real power-up, so check this first.
        g_reset_reason = RESET_OTHER;
    } else if (chip_reset & POWMAN_CHIP_RESET_HAD_BOR_BITS) {
        g_reset_reason = RESET_BROWNOUT;
    } else if (chip_reset & POWMAN_CHIP_RESET_HAD_POR_BITS) {
        g_reset_reason = RESET_POWER_ON;
    } else {
        g_reset_reason = RESET_OTHER;
    }

    // Retained hang record: reset on a real power cycle or if RAM is garbage
    if (g_reset_reason == RESET_POWER_ON || g_reset_reason == RESET_BROWNOUT ||
        g_retained.magic != RETAINED_MAGIC || g_retained.check != retained_check(&g_retained)) {
        g_retained.magic = RETAINED_MAGIC;
        g_retained.last_hang_stage = 0;
        g_retained.hangs_since_power_on = 0;
    }
    // The network reboot backoff counter must also start fresh after power-on
    if (g_reset_reason == RESET_POWER_ON || g_reset_reason == RESET_BROWNOUT) {
        fault_tolerance_clear_net_reboot_count();
    }

    watchdog_caused_reset = (g_reset_reason == RESET_WATCHDOG_HANG);
    printf("Reset reason: %s\n", fault_tolerance_reset_reason_str());

    bool save_now = false;
    if (watchdog_caused_reset) {
        printf("\n!!! WATCHDOG RESET DETECTED (hung in stage '%s') !!!\n",
               fault_tolerance_stage_str(stage));
        printf("Forcing all zones OFF for safety.\n");
        zones_all_off();

        g_retained.last_hang_stage = stage;
        g_retained.hangs_since_power_on++;

        config_increment_watchdog_reset_count();
        printf("Watchdog reset count: %lu\n\n",
               (unsigned long)config_get_watchdog_reset_count());
        save_now = true;  // Rare and important: record it right away
    }
    g_retained.check = retained_check(&g_retained);

    // Chip temperature sensor
    adc_init();
    adc_set_temp_sensor_enabled(true);
    g_adc_ready = true;

    return save_now;
}

bool was_watchdog_reset(void) {
    return watchdog_caused_reset;
}

reset_reason_t fault_tolerance_reset_reason(void) {
    return g_reset_reason;
}

const char *fault_tolerance_reset_reason_str(void) {
    static char buf[40];
    switch (g_reset_reason) {
    case RESET_POWER_ON:      return "power-on";
    case RESET_BROWNOUT:      return "brownout";
    case RESET_WATCHDOG_HANG: return "watchdog (hang)";
    case RESET_PLANNED:
        snprintf(buf, sizeof(buf), "planned (%s)", reboot_reason_str(g_planned_reason));
        return buf;
    default:                  return "other";
    }
}

uint32_t fault_tolerance_last_hang_stage(void) {
    return g_retained.last_hang_stage;
}

uint32_t fault_tolerance_hangs_since_power_on(void) {
    return g_retained.hangs_since_power_on;
}

void fault_tolerance_set_stage(loop_stage_t stage) {
    watchdog_hw->scratch[SCRATCH_STAGE] = (uint32_t)stage;
}

uint32_t fault_tolerance_get_net_reboot_count(void) {
    uint32_t n = watchdog_hw->scratch[SCRATCH_NETCOUNT];
    if (watchdog_hw->scratch[SCRATCH_NETCHECK] != ~n) {
        return 0;
    }
    return n;
}

void fault_tolerance_clear_net_reboot_count(void) {
    watchdog_hw->scratch[SCRATCH_NETCOUNT] = 0;
    watchdog_hw->scratch[SCRATCH_NETCHECK] = ~0u;
}

void fault_tolerance_reboot(reboot_reason_t reason) {
    printf("Rebooting (%s), turning zones off\n", reboot_reason_str(reason));
    zones_all_off();

    if (reason == REBOOT_WIFI_SELF_HEAL || reason == REBOOT_AP_RETRY) {
        uint32_t n = fault_tolerance_get_net_reboot_count() + 1;
        watchdog_hw->scratch[SCRATCH_NETCOUNT] = n;
        watchdog_hw->scratch[SCRATCH_NETCHECK] = ~n;
    }
    watchdog_hw->scratch[SCRATCH_PLANNED] = (PLANNED_MAGIC << 16) | (uint32_t)reason;

    sleep_ms(50);  // Let the log line drain over USB
    watchdog_enable(1, true);
    while (1) {
        tight_loop_contents();
    }
}

// Check zone safety timeout - call periodically from main loop (~1 second)
void fault_tolerance_check_zone_timeout(void) {
    uint8_t active_zone = zones_get_active();

    if (active_zone > 0) {
        if (!zone_safety_active || active_zone != zone_safety_zone) {
            // Zone just turned on, or a program moved straight on to the next
            // zone - (re)start the timer.
            zone_start_time_ms = to_ms_since_boot(get_absolute_time());
            zone_safety_active = true;
            zone_safety_zone = active_zone;
        } else {
            // Check if zone has been on too long
            uint32_t now_ms = to_ms_since_boot(get_absolute_time());
            uint32_t runtime_ms = now_ms - zone_start_time_ms;

            if (runtime_ms > MAX_ZONE_RUNTIME_MS) {
                // Safety timeout - force zone off
                printf("SAFETY: Zone %d exceeded max runtime (%lu ms), forcing off\n",
                       active_zone, (unsigned long)runtime_ms);
                zones_all_off();
                zone_safety_active = false;
            }
        }
    } else {
        zone_safety_active = false;
    }
}

// Save boot statistics to flash
void fault_tolerance_save_boot_stats(void) {
    printf("Saving boot statistics to flash...\n");
    if (config_save()) {
        printf("Boot statistics saved (boot=%lu, watchdog=%lu)\n",
               (unsigned long)config_get_boot_count(),
               (unsigned long)config_get_watchdog_reset_count());
    } else {
        printf("Failed to save boot statistics!\n");
    }
}

void fault_tolerance_enable_watchdog(void) {
    // pause_on_debug = true so debugging doesn't trigger reset
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    printf("Watchdog set to main-loop timeout (%dms)\n", WATCHDOG_TIMEOUT_MS);
}

float fault_tolerance_chip_temp_c(void) {
    if (!g_adc_ready) {
        return 0.0f;
    }
    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);
    uint32_t sum = 0;
    for (int i = 0; i < 8; i++) {
        sum += adc_read();
    }
    float volts = (sum / 8.0f) * 3.3f / 4096.0f;
    float temp = 27.0f - (volts - 0.706f) / 0.001721f;
    if (temp > g_max_chip_temp_c) {
        g_max_chip_temp_c = temp;
    }
    return temp;
}

float fault_tolerance_max_chip_temp_c(void) {
    return g_max_chip_temp_c;
}

uint32_t fault_tolerance_stack_free_min(void) {
    const uint32_t *p = &__StackLimit;
    const uint32_t *top = &__StackTop;
    while (p < top && *p == STACK_PAINT) {
        p++;
    }
    return (uint32_t)((uintptr_t)p - (uintptr_t)&__StackLimit);
}

void fault_tolerance_log_memory_stats(void) {
    float t = fault_tolerance_chip_temp_c();
    uint32_t stack_used = (uint32_t)((uintptr_t)&__StackTop - (uintptr_t)&__StackLimit) -
                          fault_tolerance_stack_free_min();
#if MEM_STATS
    printf("Health: chip %.1fC (max %.1fC), stack used max %lu B, lwIP heap %lu/%lu B (max %lu, err %lu)\n",
           (double)t, (double)g_max_chip_temp_c, (unsigned long)stack_used,
           (unsigned long)lwip_stats.mem.used, (unsigned long)lwip_stats.mem.avail,
           (unsigned long)lwip_stats.mem.max, (unsigned long)lwip_stats.mem.err);
#else
    printf("Health: chip %.1fC (max %.1fC), stack used max %lu B\n",
           (double)t, (double)g_max_chip_temp_c, (unsigned long)stack_used);
#endif
}
