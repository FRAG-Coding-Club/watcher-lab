// Watcher Lab Protocol (WLP v1) transport: line framing over the UART0 console.
// See watcher-lab/protocol/PROTOCOL.md.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "freertos/FreeRTOS.h"

#define LAB_PROTO_PREFIX "WLP1 "

void lab_proto_init(void);

// Serialize obj and write it as one "WLP1 {...}\n" line. Does not take ownership.
void lab_proto_send(const cJSON *obj);

// Send preformatted JSON text as one protocol line.
void lab_proto_send_text(const char *json);
// Same, but not echoed to the tap (for messages that came from the on-device UI itself).
void lab_proto_send_text_notap(const char *json);

// Observe every outgoing message (JSON text without prefix), except blobs. Used by the on-device UI.
void lab_proto_set_tap(void (*tap)(const char *json));

// Read one line from the console (without the trailing newline). Returns length, or -1 on timeout.
int lab_proto_read_line(char *buf, size_t max, TickType_t timeout);

// Wait until everything queued has gone out, then switch UART0 to a new baud rate.
void lab_proto_set_baud(int baud);
int lab_proto_get_baud(void);
