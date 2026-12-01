/*
 * Freeze tracing: a watchdog thread that logs the state of the app and, when
 * the main loop stops running, a dump of every EE thread and of the semaphores
 * they are waiting on. Everything goes to the normal debug log (Settings ->
 * "Debug Logging"), so nothing is written unless that log is enabled.
 */
#ifndef APOLLO_TRACE_H
#define APOLLO_TRACE_H

#include <stddef.h>

// Starts the watchdog thread (call once, from the main thread)
void trace_start(void);

// Called once per main-loop frame: tells the watchdog the loop is alive
void trace_frame(int menu_id);

// Remember the last step reached (a string literal); the watchdog prints it
void trace_mark(const char* what);

// Describes the network stack state ("state=up stack=1 dhcp=10 ip=..."); in http.c
int network_debug_info(char* buf, size_t len);

#define TRACE(what)	trace_mark(what)

#endif
