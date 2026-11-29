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

#ifndef __PSPEMU_TRACE_H__
#define __PSPEMU_TRACE_H__

#include <psp2/types.h>

#include <stdint.h>

/*
 * Watch what the PSP asks of ScePspemu's Media Engine and DMAC+ emulation,
 * and write it out with the caller when ScePspemu stops on a fatal error.
 */
void PspemuTraceInit(SceUID modid, uint32_t module_nid, uint32_t text_addr, uint32_t text_size);
void PspemuTraceTerm(void);

/* Start the record over: a new stream is about to be decoded. */
void PspemuTraceRestart(void);

/*
 * The session is over: have its summary and first events written to the
 * user log, by a thread that keeps out of the way of playback.
 */
void PspemuTraceSave(const char *summary);

/* Add one line to the record of recent events.  Memory only, so cheap. */
void PspemuTraceEvent(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
