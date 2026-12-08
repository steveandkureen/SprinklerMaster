#ifndef NETWORK_H
#define NETWORK_H

#include <stdbool.h>
#include "fault_tolerance.h"
#include <stdint.h>

// Initialize network (WiFi, NTP, HTTP server)
// If no WiFi credentials in flash, starts in AP mode for setup
bool network_init(void);

// WiFi health check and non-blocking reconnect state machine.
// Call every main-loop iteration; it never blocks.
void network_poll(void);

// Returns true if device is in AP setup mode (no WiFi credentials configured)
bool network_is_ap_mode(void);

// Returns true if a reboot has been requested (web UI or network self-heal)
bool network_reboot_pending(void);

// Why the pending reboot was requested
reboot_reason_t network_reboot_reason(void);

// Request a reboot from the main loop (as if from the web UI)
void network_request_reboot(void);

// Command protocol (web/CGI handlers -> main loop)
// Bits 31-24: command, 23-16: zone_id (if applicable), 15-0: duration (if applicable)
//
// CGI handlers run inside lwIP callbacks; they queue work here so zone/scheduler
// changes happen from the main loop rather than from inside the network stack.
#define NET_CMD_CONFIG_RELOAD  0x01000000
#define NET_CMD_ZONE_ON        0x02000000
#define NET_CMD_ZONE_OFF       0x03000000
#define NET_CMD_PROGRAM_RUN    0x04000000
#define NET_CMD_MASK           0xFF000000
#define NET_CMD_ZONE_ID(cmd)   (((cmd) >> 16) & 0xFF)
#define NET_CMD_DURATION(cmd)  ((cmd) & 0xFFFF)
#define NET_MAKE_ZONE_ON(id, dur) (NET_CMD_ZONE_ON | ((uint32_t)(id) << 16) | ((uint32_t)(dur) & 0xFFFF))
#define NET_MAKE_PROGRAM_RUN(id) (NET_CMD_PROGRAM_RUN | ((uint32_t)(id) << 16))

// Simple ring-buffer command queue (producer: CGI handlers, consumer: main loop)
#define NET_CMD_QUEUE_SIZE 8

typedef struct {
    volatile uint32_t cmds[NET_CMD_QUEUE_SIZE];
    volatile uint8_t head;  // Next write position (producer only)
    volatile uint8_t tail;  // Next read position (consumer only)
} net_cmd_queue_t;

extern net_cmd_queue_t g_cmd_queue;

// Push a command. Drops command if queue is full.
static inline void net_cmd_push(uint32_t cmd) {
    uint8_t next = (g_cmd_queue.head + 1) % NET_CMD_QUEUE_SIZE;
    if (next != g_cmd_queue.tail) {
        g_cmd_queue.cmds[g_cmd_queue.head] = cmd;
        g_cmd_queue.head = next;
    }
}

// Pop a command. Returns false if queue is empty.
static inline bool net_cmd_pop(uint32_t *cmd) {
    if (g_cmd_queue.head == g_cmd_queue.tail) {
        return false;
    }
    *cmd = g_cmd_queue.cmds[g_cmd_queue.tail];
    g_cmd_queue.tail = (g_cmd_queue.tail + 1) % NET_CMD_QUEUE_SIZE;
    return true;
}

#endif // NETWORK_H
