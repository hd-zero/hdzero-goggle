/*
 * What the breakup repair modules (repair_pump, frame_repair, osd_reader) need from the
 * system: a clock, threads, and a note of whether the repair was running, for the time after a
 * crash. Kept apart so that a test can put its own clock here.
 */
#ifndef REPAIR_SYS_H
#define REPAIR_SYS_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

/* The stack of every thread of the repair. musl's default is 80 KB. The deepest path is a log
   line (vfprintf and what log_printf puts on the stack), which stays below 16 KB; only pages
   that are touched take memory. */
#define REPAIR_STACK (128 * 1024)

/* Microseconds on a clock that is never set back. */
int64_t repair_now_us(void);

/* Processor time the calling thread has used, in microseconds. */
int64_t repair_thread_cpu_us(void);

/* pthread_create with REPAIR_STACK bytes of stack. Returns 0, or an error number. */
int repair_thread_start(pthread_t *thread, void *(*run)(void *), void *arg);

/* For the calling thread: the name `top -H` and /proc/PID/task/TID/comm show (15 characters
   at most), and its niceness (0: as created). */
void repair_thread_setup(const char *name, int nice);

/*
 * After a crash of the record program, script/record.sh starts it again. If REPAIR_ON_FILE
 * exists then, the repair was running, and is suspected: the script renames the file to
 * REPAIR_OFF_FILE. The repair makes that file itself when it finds that it cannot work here. For
 * as long as the file exists (/tmp is empty again after a power cycle) no frame is touched, also
 * not by a repair that runs already; and the menu program (core/dvr.c), which looks for it every
 * second or so, has the FPGA put the OSD into the recorder's picture again.
 */
#define REPAIR_ON_FILE  "/tmp/repair_breakup.on"
#define REPAIR_OFF_FILE "/tmp/repair_breakup.off"

/* Note that the repair runs, or that it was stopped in good order. */
void repair_note_running(bool running);

/* The repair cannot work here: it stays off until the next power cycle. */
void repair_give_up(void);

/* Has it been given up since power-on, by that or by a crash while it ran? */
bool repair_given_up(void);

/*
 * For calls of the media library that can wait for ever, such as stopping an encoder whose thread
 * hangs. Unless called again within so many seconds, with 0 or a new time, the program gives the
 * repair up and ends on the spot with REC_exitRESTART; script/record.sh starts it again. Without
 * that it would stand still, with the recording's file open, until the next power cycle.
 */
#define REPAIR_HANG_SECONDS 5 /* stopping an encoder and the repair pump takes some 0.3 s at most, unless something hangs */
void repair_watchdog(unsigned seconds);

#endif
