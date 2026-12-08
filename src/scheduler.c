#include "scheduler.h"
#include "config_flash.h"
#include "dht22.h"
#include "fault_tolerance.h"
#include "history.h"
#include "pico/time.h"
#include "zones.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

// Current scheduler state
static scheduler_status_t current_status = {0};

// Program run state
typedef struct {
    uint8_t active_program_id;  // 0 = no program running
    uint8_t current_step;       // index into steps[] (0-based)
    uint8_t total_steps;        // step_count from program config
} program_run_state_t;

static program_run_state_t program_state = {0};

// Freeze protection state
static bool g_freeze_active = false;

// Track configured duration for history logging
static uint16_t g_run_duration_mins = 0;
static uint32_t g_run_start_ms = 0;  // when the current zone run started

// Set when a schedule/program last-run date changes; saved to flash so that
// interval schedules keep their cadence (and nothing re-runs) across reboots.
static bool last_run_dirty = false;

// NTP sync state
static bool ntp_synced = false;
static bool ntp_timeout_logged = false;
static uint32_t ntp_wait_start_ms = 0;

// Get current time info (using thread-safe localtime_r)
static void get_current_time(int *hour, int *minute, int *day_of_week,
                             int *day_of_year, int *year) {
    // Get current time from system
    time_t now = time(NULL);
    struct tm tm_buf;
    struct tm *tm_info = localtime_r(&now, &tm_buf);

    if (tm_info) {
        *hour = tm_info->tm_hour;
        *minute = tm_info->tm_min;
        *day_of_week = tm_info->tm_wday;     // 0 = Sunday
        *day_of_year = tm_info->tm_yday + 1; // tm_yday is 0-365, we want 1-366
        *year = tm_info->tm_year + 1900;
    } else {
        // Fallback if time not available
        *hour = 0;
        *minute = 0;
        *day_of_week = 0;
        *day_of_year = 1;
        *year = 2024;
    }
}

// How late a run may still start. Covers a reboot or slow boot that spans
// the start minute. (Runs that come due while another zone is running are
// queued instead, see below, and wait as long as needed.)
#define CATCHUP_WINDOW_MIN 60

// Minutes between the scheduled time and now, if now is within the catch-up
// window after it (0 = exactly on time). -1 otherwise.
static int minutes_late(uint8_t sched_hour, uint8_t sched_minute, int hour, int minute) {
    int late = (hour * 60 + minute) - (sched_hour * 60 + sched_minute);
    return (late >= 0 && late <= CATCHUP_WINDOW_MIN) ? late : -1;
}

// Check if a weekly schedule is due (accepts raw fields)
static bool should_run_weekly(uint8_t day_mask, uint8_t sched_hour,
                              uint8_t sched_minute, uint16_t last_run_day,
                              uint16_t last_run_year, int hour, int minute,
                              int day_of_week, int day_of_year, int year) {
    if (!(day_mask & (1 << day_of_week))) {
        return false;
    }
    // Already handled today (ran or freeze-skipped)
    if (last_run_day == day_of_year && last_run_year == year) {
        return false;
    }
    return minutes_late(sched_hour, sched_minute, hour, minute) >= 0;
}

// Freeze protection only trusts a recent sensor reading. Previously a sensor
// that failed (or a DHT11 out of its 0-50C range in a hot box) left the last
// "valid" reading in place forever.
#define SENSOR_STALE_MS (10UL * 60 * 1000)

static bool sensor_reading_fresh(void) {
    if (!g_sensor_data.valid) {
        return false;
    }
    uint32_t now_ms = to_ms_since_boot(get_absolute_time());
    return (now_ms - g_sensor_data.last_read_ms) < SENSOR_STALE_MS;
}

// Check if an interval schedule should run now (accepts raw fields)
static bool should_run_interval(uint8_t day_mask, uint8_t sched_hour,
                                uint8_t sched_minute, uint16_t last_run_day,
                                uint16_t last_run_year, int hour, int minute,
                                int day_of_year, int year) {
    int late = minutes_late(sched_hour, sched_minute, hour, minute);
    if (late < 0) {
        return false;
    }

    if (last_run_year == 0) {
        // Never run: only start on the exact minute, so a schedule saved
        // just after its start time doesn't fire immediately.
        return late == 0;
    }

    int days_since_last = 0;
    if (year == last_run_year) {
        days_since_last = day_of_year - last_run_day;
    } else {
        int days_in_last_year = (last_run_year % 4 == 0) ? 366 : 365;
        days_since_last = (days_in_last_year - last_run_day) + day_of_year;
    }

    int interval = day_mask;
    if (interval < 1)
        interval = 1;

    return (days_since_last >= interval);
}

// Clear program state
static void clear_program_state(void) {
    program_state.active_program_id = 0;
    program_state.current_step = 0;
    program_state.total_steps = 0;
    current_status.active_program_id = 0;
    current_status.program_step = 0;
    current_status.program_total_steps = 0;
}

// Start running a zone - returns true if zone started successfully
static bool start_zone_run(uint8_t zone_id, uint8_t schedule_id,
                           uint16_t duration_mins) {
    if (zone_id == 0 || zone_id > MAX_ZONES) {
        return false;
    }

    if (duration_mins == 0 || duration_mins > 240) {
        return false;
    }

    // Stop any currently running zone
    if (current_status.active_zone > 0) {
        zone_off(current_status.active_zone);
    }

    // Start the new zone
    if (zone_on(zone_id)) {
        uint32_t now_ms = to_ms_since_boot(get_absolute_time());
        current_status.active_zone = zone_id;
        current_status.active_schedule_id = schedule_id;
        current_status.remaining_mins = duration_mins;
        current_status.run_end_ms = now_ms + ((uint32_t)duration_mins * 60 * 1000);
        g_run_duration_mins = duration_mins;
        g_run_start_ms = now_ms;

        printf("Zone %d started for %d min\n", zone_id, duration_mins);
        return true;
    }
    return false;
}

// Start the next valid step in a program (from current_step onward)
// Returns true if a step was started
static bool program_start_next_step(void) {
    if (program_state.active_program_id == 0) {
        return false;
    }

    const program_config_t *prog = config_get_program(program_state.active_program_id);
    if (!prog) {
        clear_program_state();
        return false;
    }

    while (program_state.current_step < prog->step_count) {
        const program_step_t *step = &prog->steps[program_state.current_step];

        // Skip invalid/empty steps
        if (step->zone_id == 0 || step->zone_id > MAX_ZONES || step->duration_mins == 0) {
            program_state.current_step++;
            continue;
        }

        // Skip disabled zones
        const zone_config_t *zone = config_get_zone(step->zone_id);
        if (!zone || !zone->enabled) {
            program_state.current_step++;
            continue;
        }

        // Start this step
        if (start_zone_run(step->zone_id, 0, step->duration_mins)) {
            // Update status for display (1-based step number)
            current_status.active_program_id = program_state.active_program_id;
            current_status.program_step = program_state.current_step + 1;
            current_status.program_total_steps = program_state.total_steps;
            printf("Program %d: step %d/%d (zone %d, %d min)\n",
                   program_state.active_program_id,
                   program_state.current_step + 1,
                   program_state.total_steps,
                   step->zone_id, step->duration_mins);
            return true;
        }

        // zone_on failed, skip this step
        program_state.current_step++;
    }

    // No more valid steps
    printf("Program %d: complete\n", program_state.active_program_id);
    clear_program_state();
    return false;
}

// Check if the current run should end
static void check_run_complete(void) {
    if (current_status.active_zone == 0) {
        return;
    }

    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    // Wrap-safe comparison (to_ms_since_boot wraps every ~49.7 days)
    if ((int32_t)(now_ms - current_status.run_end_ms) >= 0) {
        printf("Zone %d complete\n", current_status.active_zone);

        // Log completed run to history
        history_trigger_t trig = current_status.active_schedule_id > 0 ? HIST_SCHEDULE :
                                 (program_state.active_program_id > 0 ? HIST_PROGRAM : HIST_MANUAL);
        history_log(current_status.active_zone, trig, (int16_t)(g_run_duration_mins * 60));

        zone_off(current_status.active_zone);
        current_status.active_zone = 0;
        current_status.active_schedule_id = 0;
        current_status.remaining_mins = 0;

        // If a program is active, advance to next step
        if (program_state.active_program_id > 0) {
            program_state.current_step++;
            program_start_next_step();
        }
    } else {
        // Update remaining time for display
        uint32_t remaining_ms = current_status.run_end_ms - now_ms;
        current_status.remaining_mins = (remaining_ms + 59999) / 60000; // Round up
    }
}

// ---------------------------------------------------------------------------
// Pending-run queue
//
// Previously a schedule only started if nothing else was running during its
// start minute, so two schedules with the same start time (or one that came
// due during a long program) silently never ran. Now due runs are queued and
// started in order as soon as the controller is free.
// ---------------------------------------------------------------------------
#define RUN_QUEUE_SIZE 8
#define RUN_KIND_SCHEDULE 1
#define RUN_KIND_PROGRAM  2

typedef struct {
    uint8_t kind;
    uint8_t id;
} queued_run_t;

static queued_run_t run_queue[RUN_QUEUE_SIZE];
static int run_queue_len = 0;

static bool run_queue_contains(uint8_t kind, uint8_t id) {
    for (int i = 0; i < run_queue_len; i++) {
        if (run_queue[i].kind == kind && run_queue[i].id == id) {
            return true;
        }
    }
    return false;
}

static void run_queue_push(uint8_t kind, uint8_t id) {
    if (run_queue_contains(kind, id)) {
        return;
    }
    if (run_queue_len >= RUN_QUEUE_SIZE) {
        printf("Scheduler: run queue full, dropping %s %d\n",
               kind == RUN_KIND_SCHEDULE ? "schedule" : "program", id);
        return;
    }
    run_queue[run_queue_len].kind = kind;
    run_queue[run_queue_len].id = id;
    run_queue_len++;
    printf("Scheduler: queued %s %d (%d waiting)\n",
           kind == RUN_KIND_SCHEDULE ? "schedule" : "program", id, run_queue_len);
}

static bool run_queue_pop(queued_run_t *out) {
    if (run_queue_len == 0) {
        return false;
    }
    *out = run_queue[0];
    for (int i = 1; i < run_queue_len; i++) {
        run_queue[i - 1] = run_queue[i];
    }
    run_queue_len--;
    return true;
}

static bool scheduler_busy(void) {
    return current_status.active_zone > 0 || program_state.active_program_id > 0;
}

// Find schedules and programs that are due and queue them (or record a
// freeze skip). Nothing is started here.
static void collect_due_runs(int hour, int minute, int day_of_week,
                             int day_of_year, int year) {
    for (int i = 1; i <= MAX_SCHEDULES; i++) {
        const schedule_config_t *sched = config_get_schedule(i);
        if (!sched || sched->zone_id == 0 || sched->zone_id > MAX_ZONES || !sched->enabled) {
            continue;
        }
        if (run_queue_contains(RUN_KIND_SCHEDULE, i)) {
            continue;
        }

        bool due = false;
        if (sched->type == SCHEDULE_TYPE_PERMANENT) {
            due = should_run_weekly(sched->day_mask, sched->hour, sched->minute,
                                    sched->last_run_day, sched->last_run_year,
                                    hour, minute, day_of_week, day_of_year, year);
        } else if (sched->type == SCHEDULE_TYPE_INTERVAL) {
            due = should_run_interval(sched->day_mask, sched->hour, sched->minute,
                                      sched->last_run_day, sched->last_run_year,
                                      hour, minute, day_of_year, year);
        }
        if (!due) {
            continue;
        }

        if (g_freeze_active) {
            printf("Schedule %d: skipped (freeze protection)\n", i);
            history_log(sched->zone_id, HIST_FREEZE_SKIP, 0);
            config_set_schedule_last_run(i, day_of_year, year);
            last_run_dirty = true;
            continue;
        }
        run_queue_push(RUN_KIND_SCHEDULE, i);
    }

    for (int i = 1; i <= MAX_PROGRAMS; i++) {
        const program_config_t *prog = config_get_program(i);
        if (!prog || !prog->enabled || prog->step_count == 0) {
            continue;
        }
        if (run_queue_contains(RUN_KIND_PROGRAM, i) ||
            program_state.active_program_id == i) {
            continue;
        }

        bool due = false;
        if (prog->type == SCHEDULE_TYPE_PERMANENT) {
            due = should_run_weekly(prog->day_mask, prog->hour, prog->minute,
                                    prog->last_run_day, prog->last_run_year,
                                    hour, minute, day_of_week, day_of_year, year);
        } else if (prog->type == SCHEDULE_TYPE_INTERVAL) {
            due = should_run_interval(prog->day_mask, prog->hour, prog->minute,
                                      prog->last_run_day, prog->last_run_year,
                                      hour, minute, day_of_year, year);
        }
        if (!due) {
            continue;
        }

        if (g_freeze_active) {
            printf("Program %d '%s': skipped (freeze protection)\n", i, prog->name);
            history_log(1, HIST_FREEZE_SKIP, 0);  // zone 1 placeholder for program-level skip
            config_set_program_last_run(i, day_of_year, year);
            last_run_dirty = true;
            continue;
        }
        run_queue_push(RUN_KIND_PROGRAM, i);
    }
}

// If nothing is running, start the next queued run
static void start_next_queued(int day_of_year, int year) {
    queued_run_t run;
    while (!scheduler_busy() && run_queue_pop(&run)) {
        if (run.kind == RUN_KIND_SCHEDULE) {
            const schedule_config_t *sched = config_get_schedule(run.id);
            if (!sched || !sched->enabled || sched->zone_id == 0) {
                continue;  // Deleted or disabled while waiting
            }
            // Mark handled whether or not it starts, so a disabled zone
            // doesn't make it retry every poll.
            config_set_schedule_last_run(run.id, day_of_year, year);
            last_run_dirty = true;
            if (g_freeze_active) {
                printf("Schedule %d: skipped (freeze protection)\n", run.id);
                history_log(sched->zone_id, HIST_FREEZE_SKIP, 0);
                continue;
            }
            printf("Schedule %d: starting zone %d\n", run.id, sched->zone_id);
            if (!start_zone_run(sched->zone_id, run.id, sched->duration_mins)) {
                printf("Schedule %d: zone %d could not start (disabled or invalid)\n",
                       run.id, sched->zone_id);
            }
        } else {
            const program_config_t *prog = config_get_program(run.id);
            if (!prog || !prog->enabled || prog->step_count == 0) {
                continue;
            }
            config_set_program_last_run(run.id, day_of_year, year);
            last_run_dirty = true;
            if (g_freeze_active) {
                printf("Program %d '%s': skipped (freeze protection)\n", run.id, prog->name);
                history_log(1, HIST_FREEZE_SKIP, 0);
                continue;
            }
            printf("Program %d '%s' triggered by schedule\n", run.id, prog->name);
            scheduler_run_program(run.id);
        }
    }
}

// Initialize scheduler (no task creation, just setup)
void scheduler_init(void) {
    printf("Scheduler initialized\n");

    // Set timezone from config
    const char* tz = config_get_timezone();
    setenv("TZ", tz, 1);
    tzset();

    // Record when we started waiting for NTP
    ntp_wait_start_ms = to_ms_since_boot(get_absolute_time());
}

// Polling function - called periodically from main loop
void scheduler_poll(void) {
    // Check NTP sync status
    if (!ntp_synced) {
        if (time(NULL) >= 1000000000) {
            ntp_synced = true;
            printf("Scheduler: NTP synced, time is valid\n");
        } else {
            // Check for timeout
            uint32_t now_ms = to_ms_since_boot(get_absolute_time());
            if (!ntp_timeout_logged && (now_ms - ntp_wait_start_ms) > NTP_SYNC_TIMEOUT_MS) {
                printf("Scheduler: NTP sync timeout\n");
                printf("Scheduler: Continuing without schedules until NTP syncs\n");
                ntp_timeout_logged = true;
            }
            // Don't run schedules without valid time
            return;
        }
    }

    // Update freeze protection state
    g_freeze_active = (sensor_reading_fresh() && g_sensor_data.temperature_f <= 35);

    // Check if current run is complete
    check_run_complete();

    int hour, minute, day_of_week, day_of_year, year;
    get_current_time(&hour, &minute, &day_of_week, &day_of_year, &year);

    // Queue anything that is due, then start the next run if we're free
    collect_due_runs(hour, minute, day_of_week, day_of_year, year);
    start_next_queued(day_of_year, year);

    // Persist last-run dates (at most a few flash writes per day)
    if (last_run_dirty) {
        last_run_dirty = false;
        if (!config_save()) {
            printf("Scheduler: Failed to persist last-run dates\n");
        }
    }
}

void scheduler_manual_run(uint8_t zone_id, uint16_t duration_mins) {
    // Manual control aborts any running program
    clear_program_state();
    start_zone_run(zone_id, 0, duration_mins);
}

void scheduler_stop_current(void) {
    // Work out how this run was started before clearing program state
    bool was_program = program_state.active_program_id > 0;

    // Stop aborts any running program, and anything waiting to run
    clear_program_state();
    if (run_queue_len > 0) {
        // Mark the cancelled runs as done for today, otherwise the catch-up
        // window would queue them straight back up on the next poll
        printf("Scheduler: Stop also cancels %d queued run(s)\n", run_queue_len);
        int hour, minute, day_of_week, day_of_year, year;
        get_current_time(&hour, &minute, &day_of_week, &day_of_year, &year);
        for (int i = 0; i < run_queue_len; i++) {
            if (run_queue[i].kind == RUN_KIND_SCHEDULE) {
                config_set_schedule_last_run(run_queue[i].id, day_of_year, year);
            } else {
                config_set_program_last_run(run_queue[i].id, day_of_year, year);
            }
        }
        last_run_dirty = true;
        run_queue_len = 0;
    }
    if (current_status.active_zone > 0) {
        printf("Scheduler: Stopping zone %d\n", current_status.active_zone);

        // Log early stop with elapsed duration
        uint32_t elapsed_ms = to_ms_since_boot(get_absolute_time()) - g_run_start_ms;
        uint32_t elapsed_s = elapsed_ms / 1000;
        if (elapsed_s > (uint32_t)g_run_duration_mins * 60) elapsed_s = (uint32_t)g_run_duration_mins * 60;
        int16_t elapsed_sec = (int16_t)elapsed_s;
        history_trigger_t trig = current_status.active_schedule_id > 0 ? HIST_SCHEDULE :
                                 (was_program ? HIST_PROGRAM : HIST_MANUAL);
        history_log(current_status.active_zone, trig, elapsed_sec);

        zone_off(current_status.active_zone);
        current_status.active_zone = 0;
        current_status.active_schedule_id = 0;
        current_status.remaining_mins = 0;
    }
}

void scheduler_run_program(uint8_t program_id) {
    const program_config_t *prog = config_get_program(program_id);
    if (!prog || prog->step_count == 0) {
        printf("Scheduler: Invalid program %d\n", program_id);
        return;
    }

    // Stop anything currently running
    if (current_status.active_zone > 0) {
        zone_off(current_status.active_zone);
        current_status.active_zone = 0;
        current_status.active_schedule_id = 0;
        current_status.remaining_mins = 0;
    }

    // Set up program state
    program_state.active_program_id = program_id;
    program_state.current_step = 0;
    program_state.total_steps = prog->step_count;

    printf("Scheduler: Starting program %d '%s' (%d steps)\n",
           program_id, prog->name, prog->step_count);

    // Start the first valid step
    if (!program_start_next_step()) {
        printf("Scheduler: Program %d has no valid steps\n", program_id);
    }
}

scheduler_status_t scheduler_get_status(void) {
    return current_status;
}

bool scheduler_is_freeze_active(void) {
    return g_freeze_active;
}

// True if the clock is valid and a schedule/program will (or may) start in
// the next `minutes` minutes, or something is running or queued. Used to
// avoid self-heal reboots right before a watering run.
bool scheduler_run_expected_within(int minutes) {
    if (scheduler_busy() || run_queue_len > 0) {
        return true;
    }
    if (!ntp_synced) {
        return false;
    }

    int hour, minute, day_of_week, day_of_year, year;
    get_current_time(&hour, &minute, &day_of_week, &day_of_year, &year);
    int now_min = hour * 60 + minute;

    for (int i = 1; i <= MAX_SCHEDULES; i++) {
        const schedule_config_t *s = config_get_schedule(i);
        if (!s || s->zone_id == 0 || !s->enabled) {
            continue;
        }
        if (s->type == SCHEDULE_TYPE_PERMANENT && !(s->day_mask & (1 << day_of_week))) {
            continue;
        }
        int ahead = (s->hour * 60 + s->minute) - now_min;
        if (ahead >= 0 && ahead <= minutes) {
            return true;
        }
    }
    for (int i = 1; i <= MAX_PROGRAMS; i++) {
        const program_config_t *p = config_get_program(i);
        if (!p || !p->enabled || p->step_count == 0) {
            continue;
        }
        if (p->type == SCHEDULE_TYPE_PERMANENT && !(p->day_mask & (1 << day_of_week))) {
            continue;
        }
        int ahead = (p->hour * 60 + p->minute) - now_min;
        if (ahead >= 0 && ahead <= minutes) {
            return true;
        }
    }
    return false;
}

// For a weekly schedule/program being saved: if its start time has already
// passed today, mark today as handled so the catch-up window doesn't start
// it the moment it is saved. It runs from its next scheduled day.
void scheduler_mark_passed_today(uint8_t type, uint8_t hour, uint8_t minute,
                                 uint16_t *last_run_day, uint16_t *last_run_year) {
    if (type != SCHEDULE_TYPE_PERMANENT || time(NULL) < 1000000000) {
        return;
    }
    int now_hour, now_minute, day_of_week, day_of_year, year;
    get_current_time(&now_hour, &now_minute, &day_of_week, &day_of_year, &year);
    if (hour * 60 + minute <= now_hour * 60 + now_minute) {
        *last_run_day = (uint16_t)day_of_year;
        *last_run_year = (uint16_t)year;
    }
}

int scheduler_queued_count(void) {
    return run_queue_len;
}
