#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <malloc.h>
#include <kernel.h>
#include <timer.h>

#include "trace.h"
#include "music.h"
#include "ps2pad.h"

#define WATCHDOG_STACK_SIZE	(32 * 1024)
#define WATCHDOG_PRIORITY	10		// above the main thread (64): it runs even if main spins
#define REPORT_EVERY		5		// seconds between the normal reports
#define THREAD_DUMP_EVERY	2		// every 2nd normal report also lists the threads
#define RING_SIZE		16
#define MAX_THREAD_ID		256

// dbglogger_log is wrapped by the linker (-Wl,--wrap=dbglogger_log, see CMakeLists.txt)
extern void __real_dbglogger_log(const char* fmt, ...);

static int log_sema = -1;
static int main_tid = -1;
static int watchdog_tid = -1;
static uint8_t watchdog_stack[WATCHDOG_STACK_SIZE] __attribute__((aligned(16)));

static volatile unsigned int frames = 0;
static volatile int cur_menu = 0;
static volatile unsigned int ring_pos = 0;
static const char* volatile ring_what[RING_SIZE];
static volatile unsigned int ring_ms[RING_SIZE];

static unsigned int now_ms(void)
{
	return (unsigned int) (GetTimerSystemTime() / (kBUSCLK / 1000));
}

void trace_mark(const char* what)
{
	unsigned int p = (ring_pos++) % RING_SIZE;

	ring_ms[p] = now_ms();
	ring_what[p] = what;
}

void trace_frame(int menu_id)
{
	frames++;

	if (menu_id != cur_menu)
	{
		__real_dbglogger_log("[trace] menu %d -> %d (frame %u)", cur_menu, menu_id, frames);
		cur_menu = menu_id;
	}
}

/*
 * Every LOG() in the app goes through here: the log file is opened and closed
 * for each line, so the watchdog and the main thread must not write at the
 * same time. The main thread never waits for long: if the log is busy for
 * ~200 ms (watchdog stuck in a write) the line is dropped.
 */
void __wrap_dbglogger_log(const char* fmt, ...)
{
	char buffer[1024];
	va_list arg;
	int i;

	va_start(arg, fmt);
	vsnprintf(buffer, sizeof(buffer), fmt, arg);
	va_end(arg);

	if (log_sema < 0)
	{
		__real_dbglogger_log("%s", buffer);
		return;
	}

	for (i = 0; i < 20; i++)
	{
		if (PollSema(log_sema) >= 0)
		{
			__real_dbglogger_log("%s", buffer);
			SignalSema(log_sema);
			return;
		}

		usleep(10 * 1000);
	}
}

static char thread_state(int status)
{
	switch (status)
	{
	case THS_RUN:         return 'R';
	case THS_READY:       return 'r';
	case THS_WAIT:        return 'W';
	case THS_SUSPEND:     return 'S';
	case THS_WAITSUSPEND: return 'X';
	case THS_DORMANT:     return 'D';
	}
	return '?';
}

// One line with every started thread: id:state wait priority entry-point
static void report_threads(const char* tag)
{
	char line[1400];
	int sema_ids[32];
	int nsema = 0, n = 0, id, i;
	ee_thread_status_t ts;
	ee_sema_t sema;

	n += snprintf(line + n, sizeof(line) - n, "[trace] %s threads:", tag);

	for (id = 1; id < MAX_THREAD_ID && n < (int) sizeof(line) - 80; id++)
	{
		if (ReferThreadStatus(id, &ts) < 0 || ts.status == THS_DORMANT)
			continue;

		n += snprintf(line + n, sizeof(line) - n, " %s%d:%c", (id == main_tid) ? "MAIN" : (id == watchdog_tid) ? "WD" : "t", id, thread_state(ts.status));

		if (ts.status & THS_WAIT)
		{
			if (ts.waitType == TSW_SEMA)
			{
				n += snprintf(line + n, sizeof(line) - n, "/sem%u", ts.waitId);

				for (i = 0; i < nsema && sema_ids[i] != (int) ts.waitId; i++);
				if (i == nsema && nsema < 32)
					sema_ids[nsema++] = ts.waitId;
			}
			else
				n += snprintf(line + n, sizeof(line) - n, "/%s", (ts.waitType == TSW_SLEEP) ? "slp" : "wait");
		}

		n += snprintf(line + n, sizeof(line) - n, "/p%d/f%06x", ts.current_priority, (unsigned int) (uintptr_t) ts.func & 0xFFFFFF);

		if (ts.wakeupCount)
			n += snprintf(line + n, sizeof(line) - n, "/wk%u", ts.wakeupCount);
	}

	__real_dbglogger_log("%s", line);

	// the semaphores some thread is blocked on: count 0 with waiters = held by someone
	if (nsema)
	{
		n = snprintf(line, sizeof(line), "[trace] %s semaphores:", tag);

		for (i = 0; i < nsema && n < (int) sizeof(line) - 60; i++)
			if (ReferSemaStatus(sema_ids[i], &sema) >= 0)
				n += snprintf(line + n, sizeof(line) - n, " sem%d(count=%d/%d waiting=%d)", sema_ids[i], sema.count, sema.max_count, sema.wait_threads);

		__real_dbglogger_log("%s", line);
	}
}

static void report_ring(void)
{
	char line[600];
	unsigned int pos = ring_pos, now = now_ms();
	int n, i;

	n = snprintf(line, sizeof(line), "[trace] last steps (ms ago):");

	for (i = 8; i >= 1; i--)
	{
		unsigned int p = (pos - i) % RING_SIZE;

		if (pos >= (unsigned int) i && ring_what[p])
			n += snprintf(line + n, sizeof(line) - n, " %s(-%u)", ring_what[p], now - ring_ms[p]);
	}

	__real_dbglogger_log("%s", line);
}

static void report_state(const char* tag, unsigned int stalled)
{
	struct mallinfo mi = mallinfo();
	unsigned int calls = 0;
	int peak = 0;
	char net[200];
	const char* last = ring_pos ? ring_what[(ring_pos - 1) % RING_SIZE] : "-";

	music_get_stats(&calls, &peak);

	__real_dbglogger_log("[trace] %s up=%us frames=%u stalled=%us menu=%d idle=%u last=%s heap=%dK/%dK audio=%u/%d",
		tag, now_ms() / 1000, frames, stalled, cur_menu, ps2PadGetConf()->idle, last ? last : "-",
		mi.uordblks / 1024, mi.arena / 1024, calls, peak);

	// network_debug_info() calls into lwIP: it goes last, so that if it ever
	// blocks, the line above is already in the log and this one is missing
	net[0] = 0;
	network_debug_info(net, sizeof(net));
	__real_dbglogger_log("[trace] %s net: %s", tag, net);
}

static void watchdog_thread(void* arg)
{
	unsigned int last_frames = 0xFFFFFFFF, stalled = 0, tick = 0, reports = 0;

	for (;;)
	{
		usleep(1000 * 1000);
		tick++;

		if (frames == last_frames)
			stalled++;
		else
			stalled = 0;
		last_frames = frames;

		// every REPORT_EVERY seconds; while stalled, every second at first, then every 5
		int stall_report = (stalled && (stalled <= 5 || (stalled % 5) == 0));
		if (!stall_report && (tick % REPORT_EVERY))
			continue;

		if (PollSema(log_sema) < 0)
			continue;

		if (stalled)
		{
			report_state("STALL", stalled);
			report_ring();
			report_threads("STALL");
		}
		else
		{
			report_state("alive", 0);

			if ((++reports % THREAD_DUMP_EVERY) == 0)
				report_threads("alive");
		}

		SignalSema(log_sema);
	}
}

void trace_start(void)
{
	ee_sema_t sema = { .init_count = 1, .max_count = 1 };
	ee_thread_t thread;
	extern void* _gp;

	main_tid = GetThreadId();
	log_sema = CreateSema(&sema);

	memset(&thread, 0, sizeof(thread));
	thread.func = (void*) &watchdog_thread;
	thread.stack = watchdog_stack;
	thread.stack_size = sizeof(watchdog_stack);
	thread.gp_reg = &_gp;
	thread.initial_priority = WATCHDOG_PRIORITY;

	watchdog_tid = CreateThread(&thread);
	if (watchdog_tid < 0)
	{
		__real_dbglogger_log("[trace] can't create the watchdog thread (%d)", watchdog_tid);
		return;
	}

	StartThread(watchdog_tid, NULL);
	__real_dbglogger_log("[trace] watchdog started: main thread %d, watchdog %d, built " __DATE__ " " __TIME__, main_tid, watchdog_tid);
}
