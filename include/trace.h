/*
 * Freeze tracing. Log lines are kept in RAM and written to the log file
 * (Settings -> "Debug Logging") from the main loop every couple of seconds,
 * never while the network is being used: a USB write in the middle of a
 * network transfer is known to hang this app (see http.c). A watchdog thread
 * watches the main loop and, if it stops, reports every thread and the
 * semaphores they wait on.
 */
#ifndef APOLLO_TRACE_H
#define APOLLO_TRACE_H

#include <stddef.h>

// Starts the watchdog thread (call once, from the main thread)
void trace_start(void);

// Called once per main-loop frame: tells the watchdog the loop is alive,
// and writes the buffered log lines to the file when it's safe to do so
void trace_frame(int menu_id);

// Remember the last step reached (a string literal); the watchdog prints it
void trace_mark(const char* what);

// The log file the buffered lines go to (NULL: logging is off)
void trace_set_file(const char* path);

// Network use in progress (nestable): the log file isn't touched meanwhile
void trace_busy(int enter);

// Gives the calling thread a name in the thread tables (call it first thing in the thread)
void trace_name_thread(const char* name);

// True once the network stack has been started (it can't be stopped again)
int network_stack_active(void);

// One round trip to the IOP's NETMAN RPC server (link status): doesn't return if the IOP is stuck
int network_probe_link(void);

// Describes the network stack state ("state=up stack=1 dhcp=10 ip=..."); in http.c
int network_debug_info(char* buf, size_t len);

#define TRACE(what)	trace_mark(what)

#endif
