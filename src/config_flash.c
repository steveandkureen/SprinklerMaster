#include "config_flash.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "pico/flash.h"
#include <stddef.h>
#include <string.h>
#include <stdio.h>

// Flash storage: two 4 KB sectors at the end of flash, used alternately
// ("A/B"). Each save goes to the slot that does NOT hold the newest good
// copy, and carries a sequence number. If power is lost mid-write, the other
// slot still has a complete, valid config, so settings can never be wiped.
//
// Slot 1 is the original single-sector location, so configs written by older
// firmware (no sequence trailer) are still found and loaded.
#define CONFIG_SLOT_COUNT 2
#define CONFIG_SLOT_OFFSET(n) (PICO_FLASH_SIZE_BYTES - (CONFIG_SLOT_COUNT - (n)) * FLASH_SECTOR_SIZE)
#define CONFIG_SLOT_ADDR(n) (XIP_BASE + CONFIG_SLOT_OFFSET(n))
#define CONFIG_LEGACY_SLOT 1

// Sequence trailer stored right after the config structure in each slot
#define TRAILER_MAGIC 0x51455343u  // "CSEQ"
typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t seq_inv;
} config_trailer_t;
#define TRAILER_OFFSET ((sizeof(sprinkler_config_t) + 3u) & ~3u)

static int g_active_slot = -1;     // Slot holding the newest valid config
static uint32_t g_active_seq = 0;

// Current configuration in RAM
static sprinkler_config_t g_config;

// Default zone names
static const char* default_zone_names[MAX_ZONES] = {
    "Zone 1", "Zone 2", "Zone 3", "Zone 4",
    "Zone 5", "Zone 6", "Zone 7", "Zone 8"
};

// Default GPIO pins for each zone
static const uint8_t default_zone_pins[MAX_ZONES] = {
    ZONE_1_PIN, ZONE_2_PIN, ZONE_3_PIN, ZONE_4_PIN,
    ZONE_5_PIN, ZONE_6_PIN, ZONE_7_PIN, ZONE_8_PIN
};

// CRC32 lookup table (polynomial 0xEDB88320)
static uint32_t crc32_table[256];
static bool crc32_table_initialized = false;

// Initialize CRC32 lookup table
static void crc32_init_table(void) {
    if (crc32_table_initialized) return;

    for (uint32_t i = 0; i < 256; i++) {
        uint32_t crc = i;
        for (int j = 0; j < 8; j++) {
            if (crc & 1) {
                crc = (crc >> 1) ^ 0xEDB88320;
            } else {
                crc >>= 1;
            }
        }
        crc32_table[i] = crc;
    }
    crc32_table_initialized = true;
}

// Calculate CRC32 of data
static uint32_t crc32_calculate(const void* data, size_t length) {
    crc32_init_table();

    const uint8_t* bytes = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFF;

    for (size_t i = 0; i < length; i++) {
        crc = crc32_table[(crc ^ bytes[i]) & 0xFF] ^ (crc >> 8);
    }

    return crc ^ 0xFFFFFFFF;
}

// Calculate CRC32 of config (excluding the crc32 field itself)
static uint32_t config_calculate_crc(const sprinkler_config_t* config) {
    // CRC covers everything except the last 4 bytes (the crc32 field)
    size_t crc_length = sizeof(sprinkler_config_t) - sizeof(uint32_t);
    return crc32_calculate(config, crc_length);
}

// Set default configuration values
static void config_set_defaults(void) {
    memset(&g_config, 0, sizeof(g_config));

    g_config.magic = CONFIG_MAGIC;
    g_config.version = CONFIG_VERSION;

    // Default WiFi (empty)
    g_config.ssid[0] = '\0';
    g_config.password[0] = '\0';

    // Default timezone (Arizona MST, no DST)
    strncpy(g_config.timezone, "MST7", MAX_TIMEZONE_LEN);
    g_config.timezone[MAX_TIMEZONE_LEN] = '\0';

    // Default zone configuration
    for (int i = 0; i < MAX_ZONES; i++) {
        strncpy(g_config.zones[i].name, default_zone_names[i], MAX_ZONE_NAME_LEN);
        g_config.zones[i].name[MAX_ZONE_NAME_LEN] = '\0';
        g_config.zones[i].gpio_pin = default_zone_pins[i];
        g_config.zones[i].enabled = 1;  // All zones enabled by default
    }

    // Default schedules (all empty/disabled)
    for (int i = 0; i < MAX_SCHEDULES; i++) {
        g_config.schedules[i].zone_id = 0;  // 0 = unused
        g_config.schedules[i].enabled = 0;
    }

    // Default programs (all empty/disabled)
    for (int i = 0; i < MAX_PROGRAMS; i++) {
        memset(&g_config.programs[i], 0, sizeof(program_config_t));
    }

    // Boot statistics start at 0
    g_config.boot_count = 0;
    g_config.watchdog_reset_count = 0;

    // Calculate CRC
    g_config.crc32 = config_calculate_crc(&g_config);
}

// Context for flash write operation
typedef struct {
    const uint8_t* data;
    size_t size;
    uint32_t offset;
} flash_write_context_t;

// Flash write callback (called by flash_safe_execute with interrupts disabled)
static void flash_write_callback(void* param) {
    flash_write_context_t* ctx = (flash_write_context_t*)param;

    // Erase the sector
    flash_range_erase(ctx->offset, FLASH_SECTOR_SIZE);

    // Write the data (must be multiple of FLASH_PAGE_SIZE)
    // Round up size to next page boundary
    size_t write_size = (ctx->size + FLASH_PAGE_SIZE - 1) & ~(FLASH_PAGE_SIZE - 1);
    flash_range_program(ctx->offset, ctx->data, write_size);
}

// Read a slot's sequence number. Returns false if the slot does not hold a
// valid config. A valid config without a trailer (written by older firmware)
// gets sequence 0.
static bool slot_read(int slot, uint32_t *seq_out) {
    const sprinkler_config_t *cfg = (const sprinkler_config_t *)CONFIG_SLOT_ADDR(slot);
    if (cfg->magic != CONFIG_MAGIC || cfg->version != CONFIG_VERSION ||
        cfg->crc32 != config_calculate_crc(cfg)) {
        return false;
    }
    const config_trailer_t *t =
        (const config_trailer_t *)(CONFIG_SLOT_ADDR(slot) + TRAILER_OFFSET);
    if (t->magic == TRAILER_MAGIC && t->seq_inv == ~t->seq) {
        *seq_out = t->seq;
    } else {
        *seq_out = 0;
    }
    return true;
}

// Initialize configuration
void config_init(void) {
    printf("Config: Initializing flash storage (A/B slots at 0x%X and 0x%X)\n",
           (unsigned)CONFIG_SLOT_OFFSET(0), (unsigned)CONFIG_SLOT_OFFSET(1));
    printf("Config: Structure size=%u bytes\n", (unsigned)sizeof(sprinkler_config_t));

    // Find the newest valid slot
    g_active_slot = -1;
    g_active_seq = 0;
    for (int slot = 0; slot < CONFIG_SLOT_COUNT; slot++) {
        uint32_t seq;
        if (slot_read(slot, &seq)) {
            printf("Config: Slot %d valid (seq %lu)\n", slot, (unsigned long)seq);
            if (g_active_slot < 0 || seq > g_active_seq) {
                g_active_slot = slot;
                g_active_seq = seq;
            }
        } else {
            printf("Config: Slot %d empty or invalid\n", slot);
        }
    }

    const uint8_t* legacy_bytes = (const uint8_t*)CONFIG_SLOT_ADDR(CONFIG_LEGACY_SLOT);
    uint16_t flash_magic = *(const uint16_t*)legacy_bytes;
    uint16_t flash_version = *(const uint16_t*)(legacy_bytes + 2);

    if (g_active_slot >= 0) {
        memcpy(&g_config, (const void *)CONFIG_SLOT_ADDR(g_active_slot), sizeof(sprinkler_config_t));
        printf("Config: Loaded slot %d (seq %lu)\n", g_active_slot, (unsigned long)g_active_seq);
    } else if (flash_magic == CONFIG_MAGIC && flash_version == 4) {
        // v4 -> v5 migration: v4 has crc32 where v5 has programs[0]
        printf("Config: Migrating v4 -> v5...\n");
        size_t v4_data_size = offsetof(sprinkler_config_t, programs);
        uint32_t v4_crc_stored = *(const uint32_t*)(legacy_bytes + v4_data_size);
        uint32_t v4_crc_calc = crc32_calculate(legacy_bytes, v4_data_size);

        if (v4_crc_stored == v4_crc_calc) {
            memset(&g_config, 0, sizeof(g_config));
            memcpy(&g_config, legacy_bytes, v4_data_size);
            g_config.version = CONFIG_VERSION;
            g_config.crc32 = config_calculate_crc(&g_config);
            config_save();
            printf("Config: Migration complete\n");
        } else {
            printf("Config: v4 CRC mismatch, using defaults\n");
            config_set_defaults();
        }
    } else {
        printf("Config: No valid configuration found, using defaults\n");
        config_set_defaults();
    }

    // Count this boot. It is written to flash lazily, with the next save
    // that happens anyway, so routine reboots don't wear the flash.
    g_config.boot_count++;
    printf("Config: Boot count = %lu (watchdog resets = %lu)\n",
           (unsigned long)g_config.boot_count,
           (unsigned long)g_config.watchdog_reset_count);

    for (int i = 0; i < MAX_ZONES; i++) {
        printf("Config: Zone %d: '%s' (GPIO %d, %s)\n",
               i + 1,
               g_config.zones[i].name,
               g_config.zones[i].gpio_pin,
               g_config.zones[i].enabled ? "enabled" : "disabled");
    }
}

// Save configuration to flash (to the other A/B slot)
bool config_save(void) {
    // Update CRC before saving
    g_config.crc32 = config_calculate_crc(&g_config);

    // Nothing changed since the newest copy in flash? Skip the write.
    if (g_active_slot >= 0 &&
        memcmp((const void *)CONFIG_SLOT_ADDR(g_active_slot), &g_config,
               sizeof(sprinkler_config_t)) == 0) {
        printf("Config: Unchanged, not writing flash\n");
        return true;
    }

    int target = (g_active_slot == 0) ? 1 : 0;
    uint32_t seq = g_active_seq + 1;
    printf("Config: Saving to slot %d (seq %lu)...\n", target, (unsigned long)seq);

    static uint8_t write_buffer[FLASH_SECTOR_SIZE] __attribute__((aligned(4)));
    memset(write_buffer, 0xFF, FLASH_SECTOR_SIZE);  // Flash erases to 0xFF
    memcpy(write_buffer, &g_config, sizeof(sprinkler_config_t));
    config_trailer_t trailer = { TRAILER_MAGIC, seq, ~seq };
    memcpy(write_buffer + TRAILER_OFFSET, &trailer, sizeof(trailer));

    flash_write_context_t ctx = {
        .data = write_buffer,
        .size = TRAILER_OFFSET + sizeof(trailer),
        .offset = CONFIG_SLOT_OFFSET(target),
    };

    // Feed watchdog before flash operation since it blocks all interrupts
    watchdog_update();

    int rc = flash_safe_execute(flash_write_callback, &ctx, 1000);
    if (rc != PICO_OK) {
        printf("Config: flash_safe_execute failed (%d)\n", rc);
        return false;
    }

    uint32_t check_seq;
    if (!slot_read(target, &check_seq) || check_seq != seq ||
        memcmp((const void *)CONFIG_SLOT_ADDR(target), &g_config, sizeof(sprinkler_config_t)) != 0) {
        printf("Config: Verification after write failed!\n");
        return false;
    }

    g_active_slot = target;
    g_active_seq = seq;
    printf("Config: Saved successfully (slot %d, seq %lu, CRC=0x%08lX)\n",
           target, (unsigned long)seq, (unsigned long)g_config.crc32);
    return true;
}

// Get pointer to current configuration
const sprinkler_config_t* config_get(void) {
    return &g_config;
}

// Set WiFi credentials
void config_set_wifi(const char* ssid, const char* password) {
    if (ssid) {
        strncpy(g_config.ssid, ssid, MAX_SSID_LEN);
        g_config.ssid[MAX_SSID_LEN] = '\0';
    }
    if (password) {
        strncpy(g_config.password, password, MAX_PASSWORD_LEN);
        g_config.password[MAX_PASSWORD_LEN] = '\0';
    }
}

const char* config_get_ssid(void) {
    return g_config.ssid;
}

const char* config_get_password(void) {
    return g_config.password;
}

// Set timezone (POSIX TZ format)
void config_set_timezone(const char* tz) {
    if (tz) {
        strncpy(g_config.timezone, tz, MAX_TIMEZONE_LEN);
        g_config.timezone[MAX_TIMEZONE_LEN] = '\0';
    }
}

const char* config_get_timezone(void) {
    // Return default if empty
    if (g_config.timezone[0] == '\0') {
        return "MST7";
    }
    return g_config.timezone;
}

// Set zone configuration
void config_set_zone(uint8_t zone_id, const char* name, uint8_t gpio_pin, bool enabled) {
    if (zone_id < 1 || zone_id > MAX_ZONES) {
        printf("Config: Invalid zone_id %d\n", zone_id);
        return;
    }

    uint8_t idx = zone_id - 1;

    if (name) {
        strncpy(g_config.zones[idx].name, name, MAX_ZONE_NAME_LEN);
        g_config.zones[idx].name[MAX_ZONE_NAME_LEN] = '\0';
    }
    g_config.zones[idx].gpio_pin = gpio_pin;
    g_config.zones[idx].enabled = enabled ? 1 : 0;
}

const zone_config_t* config_get_zone(uint8_t zone_id) {
    if (zone_id < 1 || zone_id > MAX_ZONES) {
        return NULL;
    }
    return &g_config.zones[zone_id - 1];
}

void config_set_zone_enabled(uint8_t zone_id, bool enabled) {
    if (zone_id < 1 || zone_id > MAX_ZONES) {
        return;
    }
    g_config.zones[zone_id - 1].enabled = enabled ? 1 : 0;
}

// Set schedule configuration
void config_set_schedule(uint8_t schedule_id, const schedule_config_t* schedule) {
    if (schedule_id < 1 || schedule_id > MAX_SCHEDULES || !schedule) {
        return;
    }
    memcpy(&g_config.schedules[schedule_id - 1], schedule, sizeof(schedule_config_t));
}

const schedule_config_t* config_get_schedule(uint8_t schedule_id) {
    if (schedule_id < 1 || schedule_id > MAX_SCHEDULES) {
        return NULL;
    }
    return &g_config.schedules[schedule_id - 1];
}

void config_clear_schedule(uint8_t schedule_id) {
    if (schedule_id < 1 || schedule_id > MAX_SCHEDULES) {
        return;
    }
    memset(&g_config.schedules[schedule_id - 1], 0, sizeof(schedule_config_t));
}

void config_set_schedule_last_run(uint8_t schedule_id, uint16_t day_of_year, uint16_t year) {
    if (schedule_id < 1 || schedule_id > MAX_SCHEDULES) {
        return;
    }
    g_config.schedules[schedule_id - 1].last_run_day = day_of_year;
    g_config.schedules[schedule_id - 1].last_run_year = year;
}

// Program configuration
void config_set_program(uint8_t program_id, const program_config_t* program) {
    if (program_id < 1 || program_id > MAX_PROGRAMS || !program) {
        return;
    }
    memcpy(&g_config.programs[program_id - 1], program, sizeof(program_config_t));
}

const program_config_t* config_get_program(uint8_t program_id) {
    if (program_id < 1 || program_id > MAX_PROGRAMS) {
        return NULL;
    }
    return &g_config.programs[program_id - 1];
}

void config_clear_program(uint8_t program_id) {
    if (program_id < 1 || program_id > MAX_PROGRAMS) {
        return;
    }
    memset(&g_config.programs[program_id - 1], 0, sizeof(program_config_t));
}

void config_set_program_last_run(uint8_t program_id, uint16_t day_of_year, uint16_t year) {
    if (program_id < 1 || program_id > MAX_PROGRAMS) {
        return;
    }
    g_config.programs[program_id - 1].last_run_day = day_of_year;
    g_config.programs[program_id - 1].last_run_year = year;
}

// Boot statistics
uint32_t config_get_boot_count(void) {
    return g_config.boot_count;
}

uint32_t config_get_watchdog_reset_count(void) {
    return g_config.watchdog_reset_count;
}

void config_increment_boot_count(void) {
    g_config.boot_count++;
}

void config_increment_watchdog_reset_count(void) {
    g_config.watchdog_reset_count++;
}

// Reset to factory defaults
void config_reset_to_defaults(void) {
    printf("Config: Resetting to defaults\n");
    config_set_defaults();
}

// Check if current configuration is valid
bool config_is_valid(void) {
    return g_config.magic == CONFIG_MAGIC;
}
