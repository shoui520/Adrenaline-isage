/*
	Adrenaline
	Copyright (C) 2026, Adrenaline contributors

	This program is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	This program is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
 * A record of what led up to a fatal error of ScePspemu.
 *
 * ScePspemu stops on anything it was not written for: about a hundred places
 * call its fatal error routine, nearly all with the same code (0x80010089).
 * The PSP's own log is no help then, as it ends wherever the PSP was when
 * the host stopped answering.
 *
 * So the requests the PSP sends to the Media Engine and DMAC+ emulation are
 * recorded here, on the Vita, together with what the decoder patch notes
 * (PspemuTraceEvent).  The first events of a session are kept, and the
 * latest ones; a session starts with the first access unit of a stream
 * (PspemuTraceRestart).  When the fatal error routine is entered both are written to
 * the user log, with the routine's caller: its return address and the code
 * addresses found on its stack, as offsets into ScePspemu.
 *
 * Nothing is written while a stream plays: a line in the log takes tens of
 * milliseconds, on the very thread that decodes for the PSP, and a video
 * with every call logged plays at a few frames a second.  Events only go to
 * memory.  When a session ends (PspemuTraceSave) a thread of the lowest
 * priority writes its summary and its first events.
 */

#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <taihen.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "main.h"
#include "pspemu_trace.h"

#define LOG_PATH                "ux0:data/adrenaline_user_log.txt"

/* Offset into ScePspemu, the same in every firmware Adrenaline supports */
#define OFFSET_FATAL_ERROR      0x4104

#define LIB_SCE_COMPAT          0x0F35909D
#define NID_WAIT_REQUEST        0x8176C238

/* The second Media Engine channel, which some titles are given */
#define KERMIT_MODE_ME_2        8

/* Kermit commands of the DMAC+ emulation */
#define DMACPLUS_CMD_COPY       1385
#define DMACPLUS_CMD_SET_CROP   1386
#define DMACPLUS_CMD_CSC        1387
#define DMACPLUS_CMD_LLI        1388

/* ME commands that come many times a second and tell nothing: sound */
#define ME_CMD_AUDIO_FIRST      0x60
#define ME_CMD_AUDIO_LAST       0x12F

#define EVENT_SIZE              112
#define FIRST_EVENTS            96
#define LAST_EVENTS             160

/* Sessions that may wait to be written; a chapter skip ends one after another */
#define SAVED_SESSIONS          8
#define SUMMARY_SIZE            384

#define WRITER_PRIORITY         191
#define WRITER_STACK_SIZE       0x4000

/* Words of the stack looked at for return addresses */
#define STACK_WORDS             192

static SceUID         g_fatal_hook = -1,
                      g_wait_hook  = -1;
static tai_hook_ref_t g_fatal_ref,
                      g_wait_ref;

static uint32_t g_module_nid,
                g_text_addr,
                g_text_size;

static char g_first[FIRST_EVENTS][EVENT_SIZE],
            g_last[LAST_EVENTS][EVENT_SIZE];

static volatile uint32_t g_event_count;
static volatile uint32_t g_audio_count;

/* Sessions that ended, for the writer thread */
static char     g_summary[SAVED_SESSIONS][SUMMARY_SIZE],
                g_saved_first[FIRST_EVENTS][EVENT_SIZE];
static uint32_t g_saved_first_count;

static volatile uint32_t g_summaries_saved,
                         g_summaries_written;
static volatile int      g_first_pending;

static SceUID       g_writer_thread = -1,
                    g_writer_sema   = -1;
static volatile int g_writer_exit;

////////////////////////////////////////////////////////////////////////////////
// Events
////////////////////////////////////////////////////////////////////////////////

static void WriteLines(SceUID fd, const char *title, char lines[][EVENT_SIZE], uint32_t first, uint32_t count,
                       uint32_t capacity)
{
	sceIoWrite(fd, title, strlen(title));

	for (uint32_t i = 0; i < count; i++) {
		const char *line = lines[(first + i) % capacity];

		sceIoWrite(fd, line, strlen(line));
		sceIoWrite(fd, "\n", 1);
	}
}

static SceUID OpenLog(void)
{
	return sceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
}

void PspemuTraceEvent(const char *fmt, ...)
{
	char    line[EVENT_SIZE];
	va_list list;

	int used = snprintf(line, sizeof(line), "%7u ", (unsigned)(sceKernelGetProcessTimeLow() / 1000));

	va_start(list, fmt);
	vsnprintf(line + used, sizeof(line) - used, fmt, list);
	va_end(list);

	uint32_t index = __atomic_fetch_add(&g_event_count, 1, __ATOMIC_RELAXED);

	if (index < FIRST_EVENTS) {
		memcpy(g_first[index], line, EVENT_SIZE);
	}

	memcpy(g_last[index % LAST_EVENTS], line, EVENT_SIZE);
}

void PspemuTraceRestart(void)
{
	g_event_count = 0;
	g_audio_count = 0;
}

void PspemuTraceSave(const char *summary)
{
	uint32_t slot = __atomic_fetch_add(&g_summaries_saved, 1, __ATOMIC_RELAXED) % SAVED_SESSIONS;

	snprintf(g_summary[slot], SUMMARY_SIZE, "%s", summary);

	/* The events of one session at a time: of the first that is waiting */
	if (!__atomic_exchange_n(&g_first_pending, 1, __ATOMIC_RELAXED)) {
		uint32_t count = g_event_count;

		g_saved_first_count = (count < FIRST_EVENTS) ? count : FIRST_EVENTS;
		memcpy(g_saved_first, g_first, sizeof(g_first));
	}

	if (g_writer_sema >= 0) {
		sceKernelSignalSema(g_writer_sema, 1);
	}
}

static int WriterThread(SceSize args, void *argp)
{
	while (sceKernelWaitSema(g_writer_sema, 1, NULL) >= 0 && !g_writer_exit) {
		SceUID fd = OpenLog();

		if (fd < 0) {
			continue;
		}

		uint32_t saved = g_summaries_saved;

		if (saved - g_summaries_written > SAVED_SESSIONS) {
			g_summaries_written = saved - SAVED_SESSIONS;
		}

		for (; g_summaries_written != saved; g_summaries_written++) {
			const char *line = g_summary[g_summaries_written % SAVED_SESSIONS];

			sceIoWrite(fd, line, strlen(line));
			sceIoWrite(fd, "\n", 1);
		}

		if (g_first_pending) {
			WriteLines(fd, "[TRACE]: first events (ms, event):\n", g_saved_first, 0, g_saved_first_count,
			           FIRST_EVENTS);
			g_first_pending = 0;
		}

		sceIoClose(fd);
	}

	return sceKernelExitDeleteThread(0);
}

////////////////////////////////////////////////////////////////////////////////
// Requests of the PSP
////////////////////////////////////////////////////////////////////////////////

#define ARG(n) ((unsigned)req->args[n])

static void RecordMeRequest(int mode, int cmd, const SceKermitRequest *req)
{
	unsigned me_cmd = ARG(0);

	if (me_cmd >= ME_CMD_AUDIO_FIRST && me_cmd <= ME_CMD_AUDIO_LAST) {
		__atomic_fetch_add(&g_audio_count, 1, __ATOMIC_RELAXED);
		return;
	}

	PspemuTraceEvent("me%d %d: cmd 0x%X (%08X %08X %08X %08X %08X)", mode, cmd, me_cmd,
	                 ARG(1), ARG(2), ARG(3), ARG(4), ARG(5));
}

static void RecordDmacplusRequest(int cmd, const SceKermitRequest *req)
{
	switch (cmd) {
	case DMACPLUS_CMD_SET_CROP:
		PspemuTraceEvent("crop %u,%u %ux%u", ARG(0), ARG(1), ARG(2), ARG(3));
		break;

	/* Plane 0, size word, both destinations, format word */
	case DMACPLUS_CMD_CSC:
		PspemuTraceEvent("csc plane %08X size %08X dst %08X %08X fmt %08X", ARG(0), ARG(8), ARG(9), ARG(10), ARG(11));
		break;

	/* The first link: source, destination, next link, attributes */
	case DMACPLUS_CMD_COPY:
	case DMACPLUS_CMD_LLI:
		PspemuTraceEvent("%s src %08X dst %08X next %08X attr %08X", (cmd == DMACPLUS_CMD_COPY) ? "copy" : "lli",
		                 ARG(0), ARG(1), ARG(2), ARG(3));
		break;

	default:
		PspemuTraceEvent("lowio %d (%08X %08X %08X %08X)", cmd, ARG(0), ARG(1), ARG(2), ARG(3));
		break;
	}
}

/*
 * Every server thread of ScePspemu fetches its next request here.  The
 * result is the PSP address of the request, halved.
 *
 * The import is hooked and not ScePspemu's own function around it (+0x64D0):
 * that one starts with a conditional block, which a function hook breaks.
 */
static int sceCompatWaitAndGetRequestPatched(int mode, int id)
{
	int raw = TAI_CONTINUE(int, g_wait_ref, mode, id);

	if (raw < 0 || (mode != KERMIT_MODE_ME && mode != KERMIT_MODE_ME_2 && mode != KERMIT_MODE_LOWIO)) {
		return raw;
	}

	const SceKermitRequest *req = (const SceKermitRequest *)ScePspemuConvertAddress((uint32_t)raw << 1, 0, 0);

	if (req == NULL) {
		return raw;
	}

	int cmd = req->cmd & 0xFFFF;

	if (mode == KERMIT_MODE_LOWIO) {
		RecordDmacplusRequest(cmd, req);
	} else {
		RecordMeRequest(mode, cmd, req);
	}

	return raw;
}

////////////////////////////////////////////////////////////////////////////////
// Fatal error
////////////////////////////////////////////////////////////////////////////////

static int IsCode(uint32_t value)
{
	return value - g_text_addr < g_text_size;
}

/* Thumb return addresses on the caller's stack, as offsets into ScePspemu. */
static void WriteCallers(SceUID fd, const uint32_t *sp)
{
	SceKernelThreadInfo info;
	char                line[160];

	memset(&info, 0, sizeof(info));
	info.size = sizeof(info);

	/* Only as far as the stack is known to reach */
	uint32_t words = 0;

	if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) >= 0) {
		uint32_t base = (uint32_t)info.stack,
		         at   = (uint32_t)sp;

		/* The stack is given by its lowest address; allow for its highest too */
		if (at - base < (uint32_t)info.stackSize) {
			words = (base + info.stackSize - at) / 4;
		} else if (base - at <= (uint32_t)info.stackSize) {
			words = (base - at) / 4;
		}
	}

	if (words > STACK_WORDS) {
		words = STACK_WORDS;
	}

	int used = snprintf(line, sizeof(line), "[TRACE]: thread %s, stack:", info.name);

	for (uint32_t i = 0; i < words; i++) {
		uint32_t value = sp[i];

		if (!(value & 1) || !IsCode(value)) {
			continue;
		}

		used += snprintf(line + used, sizeof(line) - used, " %05X", (unsigned)(value - 1 - g_text_addr));

		if (used > (int)sizeof(line) - 16) {
			break;
		}
	}

	line[used++] = '\n';

	sceIoWrite(fd, line, used);
}

static void FatalErrorPatched(int error)
{
	uint32_t        lr = (uint32_t)__builtin_return_address(0);
	const uint32_t *sp = __builtin_frame_address(0);

	/* Adrenaline leaves through this routine too, with no error */
	if (error != 0) {
		SceUID fd = OpenLog();

		if (fd >= 0) {
			char line[160];

			int used = snprintf(line, sizeof(line),
			                    "[TRACE]: fatal error 0x%08X, called from ScePspemu + 0x%05X (module 0x%08X)\n",
			                    error, (unsigned)((lr & ~1) - g_text_addr), (unsigned)g_module_nid);

			sceIoWrite(fd, line, used);

			WriteCallers(fd, sp);

			uint32_t count = g_event_count;

			used = snprintf(line, sizeof(line), "[TRACE]: %u events, %u sound requests left out\n",
			                (unsigned)count, (unsigned)g_audio_count);

			sceIoWrite(fd, line, used);

			WriteLines(fd, "[TRACE]: first events (ms, event):\n", g_first, 0,
			           (count < FIRST_EVENTS) ? count : FIRST_EVENTS, FIRST_EVENTS);

			if (count > FIRST_EVENTS) {
				uint32_t kept = (count < LAST_EVENTS) ? count : LAST_EVENTS;

				WriteLines(fd, "[TRACE]: last events (ms, event):\n", g_last, count - kept, kept, LAST_EVENTS);
			}

			sceIoClose(fd);
		}
	}

	TAI_CONTINUE(void, g_fatal_ref, error);
}

////////////////////////////////////////////////////////////////////////////////
// Install
////////////////////////////////////////////////////////////////////////////////

void PspemuTraceInit(SceUID modid, uint32_t module_nid, uint32_t text_addr, uint32_t text_size)
{
	g_module_nid = module_nid;
	g_text_addr  = text_addr;
	g_text_size  = text_size;

	g_writer_sema   = sceKernelCreateSema("AdrenalineTraceWriter", 0, 0, SAVED_SESSIONS, NULL);
	g_writer_thread = sceKernelCreateThread("AdrenalineTraceWriter", WriterThread, WRITER_PRIORITY,
	                                        WRITER_STACK_SIZE, 0, 0, NULL);

	if (g_writer_sema >= 0 && g_writer_thread >= 0) {
		sceKernelStartThread(g_writer_thread, 0, NULL);
	}

	g_fatal_hook = taiHookFunctionOffset(&g_fatal_ref, modid, 0, OFFSET_FATAL_ERROR, 1, FatalErrorPatched);
	g_wait_hook  = taiHookFunctionImport(&g_wait_ref, "ScePspemu", LIB_SCE_COMPAT, NID_WAIT_REQUEST,
	                                     sceCompatWaitAndGetRequestPatched);
}

void PspemuTraceTerm(void)
{
	if (g_writer_thread >= 0 && g_writer_sema >= 0) {
		g_writer_exit = 1;

		sceKernelSignalSema(g_writer_sema, 1);
		sceKernelWaitThreadEnd(g_writer_thread, NULL, NULL);
	}

	if (g_writer_sema >= 0) {
		sceKernelDeleteSema(g_writer_sema);
		g_writer_sema = -1;
	}

	g_writer_thread = -1;

	if (g_wait_hook >= 0) {
		taiHookRelease(g_wait_hook, g_wait_ref);
		g_wait_hook = -1;
	}

	if (g_fatal_hook >= 0) {
		taiHookRelease(g_fatal_hook, g_fatal_ref);
		g_fatal_hook = -1;
	}
}
