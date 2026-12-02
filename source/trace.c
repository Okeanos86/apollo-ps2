#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <malloc.h>
#include <kernel.h>
#include <timer.h>
#include <debug.h>

#include "trace.h"
#include "music.h"
#include "ps2pad.h"

#define WATCHDOG_STACK_SIZE	(32 * 1024)
#define WATCHDOG_PRIORITY	10		// above the main thread (64): it runs even if main spins
#define REPORT_EVERY		5		// seconds between the normal reports
#define THREAD_DUMP_EVERY	2		// every 2nd normal report also lists the threads
#define STALL_AFTER		3		// seconds without a frame before it counts as a stall
#define SCREEN_AFTER		5		// seconds without a frame before the report is drawn on screen
#define FLUSH_EVERY_MS		2000
#define BUSY_FLUSH_AFTER_MS	90000		// a network operation this long is a hang: write the log anyway
#define RING_SIZE		16
#define MAX_THREAD_ID		256
#define LOG_RING_BYTES		(64 * 1024)

// dbglogger_log is wrapped by the linker (-Wl,--wrap=dbglogger_log, see CMakeLists.txt)
extern void __real_dbglogger_log(const char* fmt, ...);

static int ring_sema = -1;		// protects the log ring: held for a memcpy at most
static int flush_sema = -1;		// one writer of the log file at a time
static int main_tid = -1;
static int watchdog_tid = -1;
static uint8_t watchdog_stack[WATCHDOG_STACK_SIZE] __attribute__((aligned(16)));

static char log_path[64] = "";
static char log_ring[LOG_RING_BYTES];
static volatile unsigned int log_head = 0;		// bytes ever appended
static volatile unsigned int log_flushed = 0;		// bytes ever written to the file
static volatile unsigned int log_open_fails = 0;	// consecutive failures to open the log file

static volatile unsigned int frames = 0;
static volatile int cur_menu = 0;
static volatile unsigned int ring_pos = 0;
static const char* volatile ring_what[RING_SIZE];
static volatile unsigned int ring_ms[RING_SIZE];

static volatile int busy = 0;
static volatile unsigned int busy_since = 0;

// where the watchdog is, to find out what blocks it if it ever stops
static volatile unsigned int wd_ticks = 0;
static volatile int wd_stage = 0;
static volatile int wd_dump_id = 0;

static unsigned int now_ms(void)
{
	return (unsigned int) (GetTimerSystemTime() / (kBUSCLK / 1000));
}

static void ensure_semas(void)
{
	ee_sema_t sema = { .init_count = 1, .max_count = 1 };

	if (ring_sema < 0)
		ring_sema = CreateSema(&sema);
	if (flush_sema < 0)
		flush_sema = CreateSema(&sema);
}

void trace_set_file(const char* path)
{
	ensure_semas();

	if (ring_sema >= 0)
		WaitSema(ring_sema);

	snprintf(log_path, sizeof(log_path), "%s", path ? path : "");
	log_flushed = log_head;

	if (ring_sema >= 0)
		SignalSema(ring_sema);
}

void trace_busy(int enter)
{
	if (enter)
	{
		if (busy++ == 0)
			busy_since = now_ms();
	}
	else if (busy > 0)
		busy--;
}

// One line into the RAM ring (never touches the file system)
static void trace_text(const char* text)
{
	char line[900];
	unsigned int ms = now_ms();
	int n, i;

	if (!log_path[0])
	{
		// logging to a file is off: whatever the build's own logger does (TTY / nothing)
		__real_dbglogger_log("%s", text);
		return;
	}

	ensure_semas();
	n = snprintf(line, sizeof(line), "[%u.%03u] %s\n", ms / 1000, ms % 1000, text);
	if (n >= (int) sizeof(line))
		n = sizeof(line) - 1;

	if (ring_sema >= 0)
		WaitSema(ring_sema);

	for (i = 0; i < n; i++)
		log_ring[(log_head + i) % LOG_RING_BYTES] = line[i];
	log_head += n;

	if (ring_sema >= 0)
		SignalSema(ring_sema);
}

static void trace_textf(const char* fmt, ...)
{
	char buffer[800];
	va_list arg;

	va_start(arg, fmt);
	vsnprintf(buffer, sizeof(buffer), fmt, arg);
	va_end(arg);

	trace_text(buffer);
}

// Every LOG() in the app ends up here
void __wrap_dbglogger_log(const char* fmt, ...)
{
	char buffer[800];
	va_list arg;

	va_start(arg, fmt);
	vsnprintf(buffer, sizeof(buffer), fmt, arg);
	va_end(arg);

	trace_text(buffer);
}

// Writes the buffered lines to the log file, in a single open/write/close.
// Skipped while the network is in use (unless that has taken suspiciously long).
static void trace_flush(void)
{
	unsigned int head, tail, n, first;
	FILE* fp;

	if (!log_path[0] || flush_sema < 0 || log_head == log_flushed)
		return;

	// TEST BUILD: no USB writes at all once the network stack is up
	if (network_stack_active())
		return;

	if (busy && (now_ms() - busy_since) < BUSY_FLUSH_AFTER_MS)
		return;

	if (PollSema(flush_sema) < 0)
		return;

	head = log_head;
	tail = log_flushed;
	if (head - tail > LOG_RING_BYTES)	// the ring wrapped over unwritten lines
		tail = head - LOG_RING_BYTES;

	n = head - tail;
	fp = fopen(log_path, "ab");
	if (fp)
	{
		first = LOG_RING_BYTES - (tail % LOG_RING_BYTES);
		if (first > n)
			first = n;

		fwrite(log_ring + (tail % LOG_RING_BYTES), 1, first, fp);
		if (n > first)
			fwrite(log_ring, 1, n - first, fp);
		fclose(fp);

		log_flushed = head;
		log_open_fails = 0;
	}
	else
		log_open_fails++;	// keep the lines: they're written on the next try

	SignalSema(flush_sema);
}

void trace_mark(const char* what)
{
	unsigned int p = (ring_pos++) % RING_SIZE;

	ring_ms[p] = now_ms();
	ring_what[p] = what;
}

void trace_frame(int menu_id)
{
	static unsigned int last_flush = 0, wd_last = 0, wd_changed = 0, wd_reported = 0;
	unsigned int ms = now_ms();

	frames++;

	if (menu_id != cur_menu)
	{
		trace_textf("[trace] menu %d -> %d (frame %u)", cur_menu, menu_id, frames);
		cur_menu = menu_id;
	}

	// if the watchdog itself stops, say where
	if (wd_ticks != wd_last)
	{
		wd_last = wd_ticks;
		wd_changed = ms;
	}
	else if (watchdog_tid >= 0 && ms - wd_changed > 8000 && ms - wd_reported > 10000)
	{
		wd_reported = ms;
		trace_textf("[trace] WATCHDOG STUCK: stage=%d dump_id=%d (1=state 2=threads 3=semaphores 4=flush 5=screen)", wd_stage, wd_dump_id);
	}

	if (ms - last_flush >= FLUSH_EVERY_MS)
	{
		last_flush = ms;
		trace_flush();

		if (log_open_fails == 1 || (log_open_fails && (log_open_fails % 30) == 0))
			trace_textf("[trace] can't open the log file (%u tries): lines are kept in RAM", log_open_fails);
	}
}

#define MAX_NAMES 8
static struct { int tid; char name[10]; } thread_names[MAX_NAMES];
static int thread_names_n = 0;

void trace_name_thread(const char* name)
{
	int tid = GetThreadId(), i;

	for (i = 0; i < thread_names_n; i++)
		if (thread_names[i].tid == tid)
			break;

	if (i == MAX_NAMES)
		return;
	if (i == thread_names_n)
		thread_names_n++;

	thread_names[i].tid = tid;
	snprintf(thread_names[i].name, sizeof(thread_names[i].name), "%s", name);
}

static const char* thread_label(int id, char* buf, size_t size)
{
	int i;

	if (id == main_tid)
		return "MAIN";
	if (id == watchdog_tid)
		return "WD";
	for (i = 0; i < thread_names_n; i++)
		if (thread_names[i].tid == id)
			return thread_names[i].name;

	snprintf(buf, size, "t%d", id);
	return buf;
}

// ---------------------------------------------------------------------------
// The GS / DMA waits. gsKit waits for the GS with busy loops (gsKit_finish,
// gsKit_vsync_wait, dmaKit_wait_fast), so a thread stuck there shows up as
// "running" and never as "waiting". Wrapping them (-Wl,--wrap=..., see
// CMakeLists.txt) leaves a step before and after each one.
// ---------------------------------------------------------------------------

void __real_gsKit_finish(void);
void __real_gsKit_vsync_wait(void);
void __real_gsKit_queue_exec(void* gs);
void __real_dmaKit_wait_fast(void);

void __wrap_gsKit_finish(void)
{
	trace_mark("gs:finish");
	__real_gsKit_finish();
	trace_mark("gs:finish-ok");
}

void __wrap_gsKit_vsync_wait(void)
{
	trace_mark("gs:vsync");
	__real_gsKit_vsync_wait();
	trace_mark("gs:vsync-ok");
}

void __wrap_gsKit_queue_exec(void* gs)
{
	trace_mark("gs:queue");
	__real_gsKit_queue_exec(gs);
	trace_mark("gs:queue-ok");
}

void __wrap_dmaKit_wait_fast(void)
{
	trace_mark("gs:dmawait");
	__real_dmaKit_wait_fast();
	trace_mark("gs:dmawait-ok");
}

#define REG32(a)	(*(volatile unsigned int*) (a))

// Plain reads only: reading these registers changes nothing
static void gs_registers(unsigned int* r)
{
	r[0] = REG32(0x12001000);	// GS CSR: bit1 FINISH, bit3 VSINT, bit2 HSINT
	r[1] = REG32(0x10003020);	// GIF_STAT: bit2 PSE, bit8 P3Q, bit9 P2Q, bit10 P1Q, bit11 OPH, bit12 APATH
	r[2] = REG32(0x1000A000);	// GIF DMA (ch 2) CHCR: bit8 STR (running)
	r[3] = REG32(0x1000A010);	// MADR
	r[4] = REG32(0x1000A020);	// QWC (quad words left)
	r[5] = REG32(0x1000A030);	// TADR
	r[6] = REG32(0x1000E010);	// D_STAT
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
	char line[800];
	int sema_ids[32];
	int nsema = 0, n = 0, id, i;
	ee_thread_status_t ts;
	ee_sema_t sema;
	char lbl[16];

	wd_stage = 2;
	n += snprintf(line + n, sizeof(line) - n, "[trace] %s threads:", tag);

	for (id = 1; id < MAX_THREAD_ID && n < (int) sizeof(line) - 80; id++)
	{
		wd_dump_id = id;
		if (ReferThreadStatus(id, &ts) < 0 || ts.status == THS_DORMANT || thread_state(ts.status) == '?' || !ts.func)
			continue;

		n += snprintf(line + n, sizeof(line) - n, " %s:%d:%c", thread_label(id, lbl, sizeof(lbl)), id, thread_state(ts.status));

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

	wd_dump_id = 0;
	trace_text(line);

	// the semaphores some thread is blocked on: count 0 with waiters = held by someone
	if (nsema)
	{
		wd_stage = 3;
		n = snprintf(line, sizeof(line), "[trace] %s semaphores:", tag);

		for (i = 0; i < nsema && n < (int) sizeof(line) - 60; i++)
		{
			wd_dump_id = sema_ids[i];
			if (ReferSemaStatus(sema_ids[i], &sema) >= 0)
				n += snprintf(line + n, sizeof(line) - n, " sem%d(count=%d/%d waiting=%d)", sema_ids[i], sema.count, sema.max_count, sema.wait_threads);
		}

		wd_dump_id = 0;
		trace_text(line);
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

	trace_text(line);
}

static void report_state(const char* tag, unsigned int stalled)
{
	struct mallinfo mi = mallinfo();
	unsigned int calls = 0;
	int peak = 0;
	char net[200];
	const char* last = ring_pos ? ring_what[(ring_pos - 1) % RING_SIZE] : "-";

	wd_stage = 1;
	music_get_stats(&calls, &peak);

	trace_textf("[trace] %s frames=%u stalled=%us busy=%d menu=%d idle=%u last=%s heap=%dK/%dK audio=%u/%d",
		tag, frames, stalled, busy, cur_menu, ps2PadGetConf()->idle, last ? last : "-",
		mi.uordblks / 1024, mi.arena / 1024, calls, peak);

	// network_debug_info() calls into lwIP: it goes last, so that if it ever
	// blocks, the line above is already in the buffer and this one is missing
	net[0] = 0;
	network_debug_info(net, sizeof(net));
	trace_textf("[trace] %s net: %s", tag, net);
}

/*
 * The main loop is stuck but the EE is alive: take over the screen and draw
 * the state there (libdebug's own text screen: GS + DMA only, nothing that
 * needs the IOP, USB or the network). The border color blinks every second:
 * if it does, this thread is running, i.e. the console isn't dead.
 */
#define IND "    "

static void screen_report(unsigned int stalled)
{
	static int screen_ready = 0;
	ee_thread_status_t ts;
	ee_sema_t sema;
	char tok[48], lbl[16];
	unsigned int now = now_ms(), pos = ring_pos, calls = 0;
	int id, i, peak = 0, col = 0, sema_ids[8], nsema = 0;

	DEBUG_BGCOLOR((stalled & 1) ? 0x0000FF : 0xFF0000);

	if (!screen_ready)
	{
		init_scr();
		screen_ready = 1;
	}

	music_get_stats(&calls, &peak);
	scr_clear();
	scr_setXY(0, 2);		// the TV hides the first rows and columns
	scr_printf(IND "APOLLO TRACE v8 - main loop stuck for %us\n", stalled);
	scr_printf(IND "up=%us frames=%u menu=%d idle=%u busy=%d audio=%u\n\n", now / 1000, frames, cur_menu, ps2PadGetConf()->idle, busy, calls);

	scr_printf(IND "last steps (ms ago):\n");
	for (i = 8; i >= 1; i--)
	{
		unsigned int p = (pos - i) % RING_SIZE;

		if (pos >= (unsigned int) i && ring_what[p])
			scr_printf(IND "  %s  -%u\n", ring_what[p], now - ring_ms[p]);
	}

	{
		unsigned int g1[7], g2[7];

		gs_registers(g1);
		usleep(50 * 1000);
		gs_registers(g2);

		scr_printf("\n" IND "GS csr=%08x gif=%08x dma chcr=%08x\n", g1[0], g1[1], g1[2]);
		scr_printf(IND "   madr=%08x qwc=%x tadr=%08x dstat=%08x\n", g1[3], g1[4], g1[5], g1[6]);
		scr_printf(IND "50ms later: csr=%08x gif=%08x chcr=%08x madr=%08x qwc=%x\n", g2[0], g2[1], g2[2], g2[3], g2[4]);

		// The last 6 quad words the GIF DMA read (uncached view of the same memory). A
		// complete frame ends with the FINISH packet: tag ..8001, 0x0e, then 0, 0x61
		{
			unsigned int end = g1[3] & 0x0FFFFFF0, q;

			if (end >= 0x100 && end < 0x02000000)
				for (q = 6; q >= 1; q--)
				{
					volatile unsigned int* w = (volatile unsigned int*) (0x20000000 + end - q * 16);

					scr_printf(IND "%06x: %08x %08x %08x %08x\n", end - q * 16, w[3], w[2], w[1], w[0]);
				}
		}

		{
			struct mallinfo mi = mallinfo();
			void *a = malloc(256 * 1024), *b = malloc(1024 * 1024);

			scr_printf(IND "heap used=%dK arena=%dK free=%dK malloc 256K=%s 1M=%s\n", mi.uordblks / 1024, mi.arena / 1024, mi.fordblks / 1024, a ? "ok" : "FAIL", b ? "ok" : "FAIL");
			free(a);
			free(b);
		}
	}

	// two threads per row: id state wait priority entry-point
	scr_printf("\n" IND "threads:\n");
	for (id = 1; id < MAX_THREAD_ID; id++)
	{
		int n;

		if (ReferThreadStatus(id, &ts) < 0 || ts.status == THS_DORMANT || thread_state(ts.status) == '?' || !ts.func)
			continue;

		n = snprintf(tok, sizeof(tok), "%s:%d:%c", thread_label(id, lbl, sizeof(lbl)), id, thread_state(ts.status));

		if (ts.status & THS_WAIT)
		{
			if (ts.waitType == TSW_SEMA)
			{
				n += snprintf(tok + n, sizeof(tok) - n, "/sem%u", ts.waitId);

				for (i = 0; i < nsema && sema_ids[i] != (int) ts.waitId; i++);
				if (i == nsema && nsema < 8)
					sema_ids[nsema++] = ts.waitId;
			}
			else
				n += snprintf(tok + n, sizeof(tok) - n, "/%s", (ts.waitType == TSW_SLEEP) ? "slp" : "wait");
		}

		snprintf(tok + n, sizeof(tok) - n, "/p%d/f%06x", ts.current_priority, (unsigned int) (uintptr_t) ts.func & 0xFFFFFF);

		scr_printf("%s%-26s", (col == 0) ? IND : "", tok);
		if (++col == 2)
		{
			scr_printf("\n");
			col = 0;
		}
	}
	if (col)
		scr_printf("\n");

	for (i = 0; i < nsema; i++)
		if (ReferSemaStatus(sema_ids[i], &sema) >= 0)
			scr_printf(IND "sem%d: count=%d/%d waiting=%d\n", sema_ids[i], sema.count, sema.max_count, sema.wait_threads);

}


static void watchdog_thread(void* arg)
{
	unsigned int last_frames = 0xFFFFFFFF, stalled = 0, tick = 0, reports = 0;

	for (;;)
	{
		usleep(1000 * 1000);
		wd_ticks++;
		tick++;

		// not armed until the main loop has run once (loading the app takes a while)
		if (!frames)
			continue;

		if (frames == last_frames)
			stalled++;
		else
			stalled = 0;
		last_frames = frames;

		// On screen first: it needs nothing but the EE. Not while the network is
		// being used on purpose (a download can take a while), unless it takes too long.
		if (stalled >= SCREEN_AFTER && (!busy || now_ms() - busy_since > BUSY_FLUSH_AFTER_MS))
		{
			wd_stage = 5;
			screen_report(stalled);
		}

		// every REPORT_EVERY seconds; while stalled, every second at first, then every 5
		int stall_report = (stalled >= STALL_AFTER && (stalled <= STALL_AFTER + 4 || (stalled % 5) == 0));
		if (!stall_report && (tick % REPORT_EVERY))
			continue;

		if (stall_report)
		{
			report_state("STALL", stalled);
			report_ring();
			report_threads("STALL");

			// the main loop isn't there to write the log: do it from here
			wd_stage = 4;
			trace_flush();
		}
		else
		{
			report_state("alive", 0);

			if ((++reports % THREAD_DUMP_EVERY) == 0)
				report_threads("alive");
		}

		wd_stage = 0;
	}
}

void trace_start(void)
{
	ee_thread_t thread;
	extern void* _gp;

	ensure_semas();
	main_tid = GetThreadId();

	memset(&thread, 0, sizeof(thread));
	thread.func = (void*) &watchdog_thread;
	thread.stack = watchdog_stack;
	thread.stack_size = sizeof(watchdog_stack);
	thread.gp_reg = &_gp;
	thread.initial_priority = WATCHDOG_PRIORITY;

	watchdog_tid = CreateThread(&thread);
	if (watchdog_tid < 0)
	{
		trace_textf("[trace] can't create the watchdog thread (%d)", watchdog_tid);
		return;
	}

	StartThread(watchdog_tid, NULL);
	// straight into the log file, not through the RAM buffer: if this line shows up and the buffered ones don't, the buffer is the problem
	__real_dbglogger_log("[trace] v3 watchdog started: main thread %d, watchdog %d", main_tid, watchdog_tid);
	trace_textf("[trace] watchdog started: main thread %d, watchdog %d, built " __DATE__ " " __TIME__, main_tid, watchdog_tid);
}
