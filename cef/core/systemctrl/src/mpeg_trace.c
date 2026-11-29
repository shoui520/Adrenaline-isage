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
 * Debug-only libmpeg trace (SYSTEMCTRL_DEBUG=1).
 *
 * The VSH video players call libmpeg (mpeg_vsh.prx) from user mode, so the
 * calls never cross into the kernel where systemctrl could log them. Each
 * traced import stub is pointed at a small user-mode trampoline that calls
 * the real function and records its call count, return value and the a0/t1
 * arguments in a slot, and counts entries so a call that never returns shows
 * up. MpegTraceDump() prints every slot that changed; a thread runs it once
 * the calls have stood still for a second: playback is over, or a player
 * hangs or has crashed in user mode.
 *
 * Also logs sceMeBootStart (ME firmware mode switch) and the ME heap.
 */

#ifdef DEBUG

#include <string.h>

#include <pspsdk.h>
#include <pspkernel.h>
#include <pspsysmem_kernel.h>

#include <cfwmacros.h>
#include <systemctrl.h>

#include <adrenaline_log.h>

#include "modulepatches.h"

#define MPEG_LIBRARY        "sceMpeg"
#define ME_WRAPPER_MODULE   "sceMeCodecWrapper"

#define IO_LIBRARY          "IoFileMgrForUser"
#define NID_IO_OPEN         0x109F50BC
#define NID_IO_OPEN_ASYNC   0x89AA9906

#define MAX_SLOTS           96
#define TRAMP_WORDS         20

#define OP_J                0x08000000
#define OP_JAL              0x0C000000
#define OP_MASK             0xFC000000

#define HI16(x)             ((((u32)(x)) + 0x8000) >> 16)
#define LO16(x)             (((u32)(x)) & 0xFFFF)

typedef struct {
	u32 nid;
	const char *name;
} MpegImport;

typedef struct {
	u32 count;
	u32 ret;
	u32 a0;
	u32 t1;
	u32 enter;
	u32 pad[3];
} MpegSlot;

typedef struct {
	const char *module;
	const char *name;
	u32 seen;
	u32 seen_enter;
} MpegSlotInfo;

static const MpegImport g_imports[] = {
	{ 0x682A619B, "sceMpegInit"             },
	{ 0x874624D6, "sceMpegFinish"           },
	{ 0xC132E22F, "sceMpegQueryMemSize"     },
	{ 0xD8C5F121, "sceMpegCreate"           },
	{ 0x606A4649, "sceMpegDelete"           },
	{ 0x167AFD9E, "sceMpegInitAu"           },
	{ 0xF8DCB679, "sceMpegQueryAtracEsSize" },
	{ 0x11CAB459, "sceMpeg_11CAB459"        },
	{ 0x0E3C2E9D, "sceMpegAvcDecode"        },
	{ 0xCF3547A2, "sceMpegAvcDecodeDetail2" },
	{ 0x740FCCD1, "sceMpegAvcDecodeStop"    },
	{ 0x6F314410, "sceMpegAvcDecodeGetDecodeSEI" },
	{ 0xAB0E9556, "sceMpegAvcDecodeDetailIndex"  },
	{ 0xFE246728, "sceMpegGetAvcAu"         },
	{ 0xE1CE83A7, "sceMpegGetAtracAu"       },
	{ 0x8C1E027D, "sceMpegGetPcmAu"         },
	{ 0x800C44DF, "sceMpegAtracDecode"      },
	{ 0xB240A59E, "sceMpegRingbufferPut"    },
	{ 0xB5F6DC87, "sceMpegRingbufferAvailableSize" },
	{ 0x37295ED8, "sceMpegRingbufferConstruct"     },
	{ 0x42560F23, "sceMpegRegistStream"     },
	{ 0x9DCFB7EA, "sceMpegChangeGetAuMode"  },
	{ 0x707B7629, "sceMpegFlushAllStream"   },
	{ 0x988E9E12, "sceMpeg_988E9E12"        },
	{ 0xB27711A8, "sceMpeg_B27711A8"        },
	{ 0xC2F02CDD, "sceMpeg_C2F02CDD"        },
	{ 0xD4DD6E75, "sceMpeg_D4DD6E75"        },
	{ 0xDBB60658, "sceMpeg_DBB60658"        },
	{ 0xD1CE4950, "sceMpeg_D1CE4950"        },
};

static MpegSlot     *g_slots;
static MpegSlotInfo  g_info[MAX_SLOTS];
static int           g_slot_count;

static int (*g_me_boot_start)(u32 mode);
static void *(*g_me_calloc)(SceSize num, SceSize size);
static void *(*g_me_malloc)(SceSize size);
static void  (*g_me_free)(void *ptr);

void MpegTraceDump(void)
{
	for (int i = 0; i < g_slot_count; i++) {
		MpegSlot *slot = &g_slots[i];

		if (slot->count == g_info[i].seen && slot->enter == g_info[i].seen_enter) {
			continue;
		}

		g_info[i].seen       = slot->count;
		g_info[i].seen_enter = slot->enter;

		logmsg("[MPEG] %u: %s %s #%lu%s -> %08lX (a0=%08lX t1=%08lX)\n",
		       sceKernelGetSystemTimeLow() / 1000, g_info[i].module, g_info[i].name, slot->count,
		       (slot->enter != slot->count) ? " (IN CALL)" : "",
		       slot->ret, slot->a0, slot->t1);
	}
}

/* One trampoline: call the real function, then record count/ret in the slot. */
static void WriteTrampoline(u32 *code, MpegSlot *slot, u32 target)
{
	u32 hi = HI16(slot);
	u32 lo = LO16(slot);

	code[0]  = 0x27BDFFF0;                            // addiu sp, sp, -16
	code[1]  = 0xAFBF0000;                            // sw    ra, 0(sp)
	code[2]  = 0x3C010000 | hi;                       // lui   at, hi(slot)
	code[3]  = 0x24210000 | lo;                       // addiu at, at, lo(slot)
	code[4]  = 0xAC240008;                            // sw    a0, 8(at)
	code[5]  = 0xAC29000C;                            // sw    t1, 12(at)
	code[6]  = 0x8C230010;                            // lw    v1, 16(at)
	code[7]  = 0x24630001;                            // addiu v1, v1, 1
	code[8]  = 0xAC230010;                            // sw    v1, 16(at)
	code[9]  = OP_JAL | ((target >> 2) & 0x03FFFFFF); // jal   target
	code[10] = 0x00000000;                            // nop
	code[11] = 0x3C010000 | hi;                       // lui   at, hi(slot)
	code[12] = 0x24210000 | lo;                       // addiu at, at, lo(slot)
	code[13] = 0x8C280000;                            // lw    t0, 0(at)
	code[14] = 0x25080001;                            // addiu t0, t0, 1
	code[15] = 0xAC280000;                            // sw    t0, 0(at)
	code[16] = 0xAC220004;                            // sw    v0, 4(at)
	code[17] = 0x8FBF0000;                            // lw    ra, 0(sp)
	code[18] = 0x03E00008;                            // jr    ra
	code[19] = 0x27BD0010;                            // addiu sp, sp, 16
}

/* Calls made and calls entered so far, over all slots. */
static u32 MpegTraceActivity(void)
{
	u32 activity = 0;

	for (int i = 0; i < g_slot_count; i++) {
		activity += g_slots[i].count + g_slots[i].enter;
	}

	return activity;
}

/*
 * Dumps once the calls have stood still for a second: the player is idle,
 * or stuck in a call.  Not while it plays, as every line written to the
 * Memory Stick holds up the stream being read from it.
 */
static int MpegTraceThread(SceSize args, void *argp)
{
	u32 last = 0;

	for (;;) {
		sceKernelDelayThread(1000 * 1000);

		u32 activity = MpegTraceActivity();

		if (activity == last) {
			MpegTraceDump();
		}

		last = activity;
	}

	return 0;
}

static void StartDumpThread(void)
{
	SceUID thid = sceKernelCreateThread("MpegTrace", MpegTraceThread, 0x7F, 0x1000, 0, NULL);

	if (thid >= 0) {
		sceKernelStartThread(thid, 0, NULL);
	}
}

static int FindSlot(const char *label, const char *name)
{
	for (int i = 0; i < g_slot_count; i++) {
		if (g_info[i].module == label && g_info[i].name == name) {
			return i;
		}
	}

	return -1;
}

/* Hook the sceMpeg imports of a user module (vshmain, the video players). */
static void MpegTraceModule(SceModule *mod)
{
	int count  = sizeof(g_imports) / sizeof(g_imports[0]),
	    traced = 0;

	if (g_slots == NULL) {
		SceUID uid = sceKernelAllocPartitionMemory(PSP_MEMORY_PARTITION_USER, "MpegTrace", PSP_SMEM_High,
		                                           MAX_SLOTS * (sizeof(MpegSlot) + TRAMP_WORDS * 4), NULL);
		if (uid < 0) {
			logmsg("[MPEG]: %s: alloc failed %08X\n", __func__, uid);
			return;
		}

		g_slots = sceKernelGetBlockHeadAddr(uid);
		memset(g_slots, 0, MAX_SLOTS * (sizeof(MpegSlot) + TRAMP_WORDS * 4));

		StartDumpThread();
	}

	u32 *tramps = (u32 *)(g_slots + MAX_SLOTS);

	for (int i = 0; i < count && g_slot_count < MAX_SLOTS; i++) {
		u32 stub = sctrlHENFindImportInMod(mod, MPEG_LIBRARY, g_imports[i].nid);

		if (stub == 0) {
			continue;
		}

		u32 insn = *(u32 *)stub;

		if ((insn & OP_MASK) != OP_J) {
			logmsg("[MPEG]: %s %s: stub not linked (%08lX)\n", mod->modname, g_imports[i].name, insn);
			continue;
		}

		const char *label = (strcmp(mod->modname, "vsh_module") == 0) ? "vsh" : "player";

		/* A player loaded once more takes the slots it had */
		int n = FindSlot(label, g_imports[i].name);

		if (n < 0) {
			n = g_slot_count++;
		}

		u32 target = (stub & 0xF0000000) | JUMP_TARGET(insn);
		u32 *code = tramps + n * TRAMP_WORDS;

		memset(&g_slots[n], 0, sizeof(g_slots[n]));

		g_info[n].module     = label;
		g_info[n].name       = g_imports[i].name;
		g_info[n].seen       = 0;
		g_info[n].seen_enter = 0;

		WriteTrampoline(code, &g_slots[n], target);
		_sw(JUMP(code), stub);
		_sw(0, stub + 4);

		traced++;
	}

	sctrlFlushCache();

	logmsg("[MPEG] %u: tracing %d sceMpeg imports of %s\n", sceKernelGetSystemTimeLow() / 1000, traced, mod->modname);
}

/* Which files of the disc a player opens, and when. */
static SceUID sceIoOpenTrace(const char *path, int flags, SceMode mode)
{
	SceUID res = sceIoOpen(path, flags, mode);

	logmsg("[IO] %u: open %s -> %08X\n", sceKernelGetSystemTimeLow() / 1000, path, res);
	return res;
}

static SceUID sceIoOpenAsyncTrace(const char *path, int flags, SceMode mode)
{
	SceUID res = sceIoOpenAsync(path, flags, mode);

	logmsg("[IO] %u: open async %s -> %08X\n", sceKernelGetSystemTimeLow() / 1000, path, res);
	return res;
}

static void IoTraceModule(SceModule *mod)
{
	sctrlHookImportByNID(mod, IO_LIBRARY, NID_IO_OPEN,       sceIoOpenTrace);
	sctrlHookImportByNID(mod, IO_LIBRARY, NID_IO_OPEN_ASYNC, sceIoOpenAsyncTrace);

	sctrlFlushCache();
}

static int sceMeBootStartTrace(u32 mode)
{
	MpegTraceDump();

	int res = g_me_boot_start(mode);
	logmsg("[ME] %u: sceMeBootStart(%lu) -> %08X\n", sceKernelGetSystemTimeLow() / 1000, mode, res);
	return res;
}

static void *sceMeCallocTrace(SceSize num, SceSize size)
{
	void *ptr = g_me_calloc(num, size);
	logmsg("[ME]: sceMeCalloc(%u, %08X) -> %08lX\n", num, size, (u32)ptr);
	return ptr;
}

static void *sceMeMallocTrace(SceSize size)
{
	void *ptr = g_me_malloc(size);
	logmsg("[ME]: sceMeMalloc(%08X) -> %08lX\n", size, (u32)ptr);
	return ptr;
}

static void sceMeFreeTrace(void *ptr)
{
	logmsg("[ME]: sceMeFree(%08lX)\n", (u32)ptr);
	g_me_free(ptr);
}

/* sceVshBridge_Driver: sceMeBootStart */
static void MeTraceVshBridge(SceModule *mod)
{
	g_me_boot_start = (void *)sctrlHENFindFunction(ME_WRAPPER_MODULE, "sceMeCore_driver", 0x5DFF5C50);

	if (g_me_boot_start != NULL) {
		sctrlHookImportByNID(mod, "sceMeCore_driver", 0x5DFF5C50, sceMeBootStartTrace);
		sctrlFlushCache();
	}
}

/* sceAvcodec_wrapper: ME heap (EDRAM for sceVideocodec/sceAudiocodec) */
static void MeTraceAvcodecHeap(SceModule *mod)
{
	g_me_calloc = (void *)sctrlHENFindFunction(ME_WRAPPER_MODULE, "sceMeMemory_driver", 0xC4EDA9F4);
	g_me_malloc = (void *)sctrlHENFindFunction(ME_WRAPPER_MODULE, "sceMeMemory_driver", 0x92D3BAA1);
	g_me_free   = (void *)sctrlHENFindFunction(ME_WRAPPER_MODULE, "sceMeMemory_driver", 0x6ED69327);

	if (g_me_calloc == NULL || g_me_malloc == NULL || g_me_free == NULL) {
		logmsg("[ME]: %s: sceMeMemory_driver not found\n", __func__);
		return;
	}

	sctrlHookImportByNID(mod, "sceMeMemory_driver", 0xC4EDA9F4, sceMeCallocTrace);
	sctrlHookImportByNID(mod, "sceMeMemory_driver", 0x92D3BAA1, sceMeMallocTrace);
	sctrlHookImportByNID(mod, "sceMeMemory_driver", 0x6ED69327, sceMeFreeTrace);
	sctrlFlushCache();
}

void MpegTraceOnModuleStart(SceModule *mod)
{
	const char *name = mod->modname;

	if (strcmp(name, "video_main_plugin_module") == 0) {
		MpegTraceModule(mod);
		IoTraceModule(mod);

	} else if (strcmp(name, "vsh_module") == 0 ||
	           strcmp(name, "msvideo_main_plugin_module") == 0) {
		MpegTraceModule(mod);

	} else if (strcmp(name, "sceVshBridge_Driver") == 0) {
		MeTraceVshBridge(mod);

	} else if (strcmp(name, "sceAvcodec_wrapper") == 0) {
		MeTraceAvcodecHeap(mod);
	}
}

#endif
