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
 * Media Engine video RPCs the Vita host does not implement.
 *
 * On ePSP the ME is emulated by ScePspemu: every sceMeVideo call made by
 * avcodec ends up as a kermit RPC to the Vita.  The host only implements
 * what PSP games use.  The XMB video players (UMD Video, Memory Stick video)
 * also use:
 *
 *   AVC cmd  5  frame memory query     host ignores info[19] and caps at 1 MiB,
 *                                      so every 720x480/576 sceMpegCreate fails
 *   AVC cmd  9  sceVideocodecGetSEI    host raises a fatal error
 *   AVC cmd 10  sceVideocodecGetFrameCrop
 *                                      host raises a fatal error
 *   codec 1     MPEG-4 Part 2          host raises a fatal error on every cmd
 *
 * These are answered here, the way the PSP 6.61 ME firmware (meimg.img)
 * answers them, before they reach the host.
 *
 * Interlaced streams (UMD Video) send the two fields of a frame as two
 * access units, so two decodes.  The Vita decoder only works on the pair:
 * the first field's decode has nothing new to show, yet the host reports the
 * picture it showed last as if it were.  That decode is made to report no
 * picture, so the player gets each frame once.
 *
 * The decoder gives a frame out one pair late, so the last one of a stream
 * only comes out when the decoding is stopped.  The Vita side of Adrenaline
 * puts it in ME eDRAM then, like every other, but the host reports no
 * picture for a stop.  The stop is made to report it: the UMD Video player
 * does not end a clip before it has been given the last picture of it.
 *
 * The host also leaves parts of a decode's results out, which the UMD Video
 * player reads as soon as it is given a picture:
 *
 *   picture record [9], [10]   pointers to the SEI of the picture's fields.
 *                              sceMeVideo sets them before the decode and the
 *                              host clears them: the player reads through a
 *                              null pointer and the PSP side stops dead
 *   stream record [8], [9]     the clock of the stream, which tells the
 *                              player film from video
 *   SEI and crop of the decode asked for with info[13] bits 31 and 30
 *
 * They are filled in here after every decode.
 */

#include <string.h>

#include <pspsdk.h>
#include <pspkernel.h>

#include <cfwmacros.h>
#include <systemctrl.h>

#include <adrenaline_log.h>
#include <avc_access_unit.h>

#include "modulepatches.h"

#define ME_WRAPPER_MODULE   "sceMeCodecWrapper"
#define ME_VIDEO_LIBRARY    "sceMeVideo_driver"

#define NID_ME_VIDEO_OPEN   0xC441994C
#define NID_ME_VIDEO_INIT   0xE8CD3C75
#define NID_ME_VIDEO_DECODE 0x8768915D
#define NID_ME_VIDEO_STOP   0x4D78330C
#define NID_ME_VIDEO_CMD    0x6D68B223

#define ME_INFO_VERSION     0x05100601

#define ME_CODEC_AVC        0
#define ME_CODEC_MPEG4      1

#define ME_CMD_SET_MEMORY   1
#define ME_CMD_SCAN_HEADER  2
#define ME_CMD_GET_VERSION  3
#define ME_CMD_GET_SEI      5
#define ME_CMD_GET_CROP     6

#define ME_AVC_SEI_SIZE     0xA4

/* The ME's own memory, at the bottom of the address space */
#define ME_MEMORY_SIZE      0x400000

/* info[13]: what a decode is asked to fill in besides the picture */
#define ME_DECODE_WITH_SEI  0x80000000
#define ME_DECODE_WITH_CROP 0x40000000

/* sceMeVideo return codes, as avcodec maps them */
#define ME_RET_INVALID      (-1)
#define ME_RET_ERROR        (-3)

/* AVC error codes the ME reports through info[2] */
#define ME_AVC_ERR_NO_MEM   (-5)

#define ALIGN_1K(x)         (((x) + 0x3FF) & ~0x3FF)

/* Debug builds trace every ME call made by avcodec (SYSTEMCTRL_DEBUG=1) */
#ifdef DEBUG
#	define ME_TRACE(fmt, ...) logmsg("[ME] %u: " fmt, sceKernelGetSystemTimeLow() / 1000, ##__VA_ARGS__)
#else
#	define ME_TRACE(fmt, ...)
#endif

/*
 * workArea layout (u32 words) shared by avcodec and the ME:
 *
 *   [0]  version          [2]  ME error code    [3]  decoder handle
 *   [4]  detail buffer    [11] picture records  [12] stream record
 *   [13] decode flags     [14] picture SEI      [15] picture records, count
 *   [16] width            [17] height           [18] reference frames
 *   [19] allow eDRAM      [20] SEI buffer       [21] crop buffer
 *
 * The detail buffer is filled by every decode:
 *   [2] frame width  [3] frame height  [4..7] crop left, right, top, bottom
 *   [8] pictures output
 *
 * So is a record of 11 words for each picture output:
 *   [0..7] planes    [8] first picture of the stream
 *   [9], [10] SEI of its first and second field, inside the picture SEI
 *             buffer: 0x148 bytes a picture, the second record at 0xA4
 *
 * The stream record holds what the SPS says:
 *   [8] num_units_in_tick  [9] time_scale
 */
enum {
	INFO_VERSION      = 0,
	INFO_ERROR        = 2,
	INFO_DETAIL       = 4,
	INFO_ES           = 9,
	INFO_ES_SIZE      = 10,
	INFO_RECORDS      = 11,
	INFO_STREAM       = 12,
	INFO_FLAGS        = 13,
	INFO_PICTURE_SEI  = 14,
	INFO_RECORD_COUNT = 15,
	INFO_WIDTH        = 16,
	INFO_HEIGHT       = 17,
	INFO_REFS         = 18,
	INFO_EDRAM        = 19,
	INFO_SEI          = 20,
	INFO_CROP         = 21,
};

enum {
	DETAIL_CROP_LEFT = 4,
	DETAIL_PICTURES  = 8,
};

enum {
	RECORD_FIRST_PICTURE = 8,
	RECORD_SEI           = 9,
	RECORD_SEI_SECOND    = 10,
	RECORD_WORDS         = 11,
};

enum {
	STREAM_UNITS_IN_TICK = 8,
	STREAM_TIME_SCALE    = 9,
};

#define MAX_RECORDS         4
#define PICTURE_SEI_SIZE    0x148

typedef int (*MeVideoFn)(int codec, u32 *info);
typedef int (*MeVideoCmdFn)(int codec, int cmd, u32 *info);

static MeVideoFn    g_me_video_open;
static MeVideoFn    g_me_video_init;
static MeVideoFn    g_me_video_decode;
static MeVideoFn    g_me_video_stop;
static MeVideoCmdFn g_me_video_cmd;

/* The AVC stream being decoded: its SPS and the field waiting for its pair */
static AvcStream g_avc_stream;

/* The picture held back with a first field was the first of its stream */
static int g_first_picture_held;

/* Field pairs decoded since the last stop, and the pictures reported for them */
static u32 g_pairs_decoded;
static u32 g_pairs_shown;

/*
 * ME cmd 5 (meimg.img 0x88339A90): size of the frame stores avcodec has to
 * reserve.  Each slot holds one luma and one chroma plane.  Without
 * permission to use ME eDRAM the total is capped at 1 MiB; with it, up to
 * 2 MiB stays in RAM and the remaining chroma planes move to eDRAM.
 */
static int MeAvcQueryFrameMemory(u32 *out, u32 width, u32 height, u32 refs, u32 allow_edram)
{
	u32 slots = 2*refs + 2;

	if (slots > 8) {
		return ME_AVC_ERR_NO_MEM;
	}

	u32 mb_width = (width + 15) >> 4;
	mb_width += mb_width & 1;

	u32 plane  = mb_width * height * 16,
		luma   = ALIGN_1K(plane >> 1),
		chroma = ALIGN_1K(plane >> 2),
		total  = (luma + chroma)*slots + 0x4000;

	if (!allow_edram && total > 0x100000) {
		return ME_AVC_ERR_NO_MEM;
	}

	u32 in_ram = slots;

	if (total > 0x200000) {
		do {
			total -= chroma;
			in_ram--;
		} while (in_ram != 0 && total > 0x200000);
	}

	if (in_ram == 0) {
		return ME_AVC_ERR_NO_MEM;
	}

	out[0] = total;
	out[1] = chroma * (slots - in_ram);

	return 1;
}

/*
 * The host answers what games ask (480x272) itself.  Only when it refuses
 * with its 1 MiB cap is the size worked out here, so games are unaffected.
 */
static int MeAvcSetMemory(int codec, int cmd, u32 *info)
{
	int host = g_me_video_cmd(codec, cmd, info);

	if (host >= 0 || (int)info[INFO_ERROR] != ME_AVC_ERR_NO_MEM) {
		return host;
	}

	u32 *out = (u32 *)info[INFO_DETAIL];

	int res = MeAvcQueryFrameMemory(out, info[INFO_WIDTH], info[INFO_HEIGHT],
	                                info[INFO_REFS], info[INFO_EDRAM] & 0xFF);

	sceKernelDcacheWritebackInvalidateRange(out, 8);

	ME_TRACE("%s: %lux%lu refs=%lu edram=%lu -> %d (%lu, %lu)\n", __func__,
	        info[INFO_WIDTH], info[INFO_HEIGHT], info[INFO_REFS], info[INFO_EDRAM] & 0xFF,
	        res, out[0], out[1]);

	if (res < 0) {
		info[INFO_ERROR] = res;
		return ME_RET_ERROR;
	}

	info[INFO_ERROR] = 0;
	return 0;
}

/*
 * ME cmd 9 copies the SEI record of the last decoded picture.  The Vita
 * decoder does not hand it to the guest, so report an empty one: no picture
 * timing, no pulldown.
 */
static int MeAvcGetSei(u32 *info)
{
	void *sei = (void *)info[INFO_SEI];

	if (sei == NULL) {
		return ME_RET_INVALID;
	}

	memset(sei, 0, ME_AVC_SEI_SIZE);
	sceKernelDcacheWritebackInvalidateRange(sei, ME_AVC_SEI_SIZE);

	info[INFO_ERROR] = 0;
	return 0;
}

/*
 * ME cmd 10 returns the SPS frame crop in pixels.  The host already writes
 * it into the detail buffer on every decode.
 */
static int MeAvcGetFrameCrop(u32 *info)
{
	const u32 *detail = (const u32 *)info[INFO_DETAIL];
	u32       *crop   = (u32 *)info[INFO_CROP];

	if (detail == NULL || crop == NULL) {
		return ME_RET_INVALID;
	}

	sceKernelDcacheInvalidateRange((void *)detail, 0x40);

	for (int i = 0; i < 4; i++) {
		crop[i] = detail[DETAIL_CROP_LEFT + i];
	}

	sceKernelDcacheWritebackInvalidateRange(crop, 16);

	info[INFO_ERROR] = 0;
	return 0;
}

/*
 * MPEG-4 Part 2 has no host decoder: any command for it kills ScePspemu.
 * Refuse it, so the player reports an unsupported file instead.
 */
static int MeMpeg4Unsupported(const char *what)
{
	logmsg("[WARN]: sceMeVideo %s: MPEG-4 Part 2 is not supported by the Vita host\n", what);
	return ME_RET_INVALID;
}

static int sceMeVideoOpenPatched(int codec, u32 *info)
{
	int res = (codec == ME_CODEC_MPEG4) ? MeMpeg4Unsupported("open")
	                                    : g_me_video_open(codec, info);

	ME_TRACE("video open   codec=%d -> %d err=%08lX work=%08lX\n", codec, res, info[INFO_ERROR], info[6]);
	return res;
}

static int sceMeVideoInitPatched(int codec, u32 *info)
{
	int res = (codec == ME_CODEC_MPEG4) ? MeMpeg4Unsupported("init")
	                                    : g_me_video_init(codec, info);

	/* A new decoder: nothing is known of its stream until its SPS comes */
	if (codec == ME_CODEC_AVC) {
		memset(&g_avc_stream, 0, sizeof(g_avc_stream));
		g_first_picture_held = 0;
		g_pairs_decoded      = 0;
		g_pairs_shown        = 0;
	}

	ME_TRACE("video init   codec=%d -> %d err=%08lX\n", codec, res, info[INFO_ERROR]);
	return res;
}

/*
 * Whether the PSP's CPU can read an address avcodec hands to the ME.  The
 * low 4 MiB are the ME's own memory, which only the host has: mpeg.prx keeps
 * its AVC stream buffers there (0x4A000 and 0x62400) and fills them by DMA.
 * avcodec tells the two apart the same way before it flushes the cache.
 */
static int IsMainMemory(u32 address)
{
	return (address & 0x1FFFFFFF) >= ME_MEMORY_SIZE;
}

/* What the access unit about to be decoded holds. */
static int ClassifyDecode(int codec, const u32 *info)
{
	u32 es   = info[INFO_ES],
	    size = info[INFO_ES_SIZE];

	if (codec != ME_CODEC_AVC || size == 0 || !IsMainMemory(es)) {
		return AVC_AU_UNKNOWN;
	}

	return AvcClassifyAccessUnit(&g_avc_stream, (const u8 *)es, size);
}

/*
 * Point every picture record at its SEI again.  The host reports none, so
 * the SEI itself is emptied: no picture timing, which players take as
 * progressive frames.
 */
static void MeAvcRestorePictureSei(u32 *info)
{
	u32 *records = (u32 *)info[INFO_RECORDS],
	     sei     = info[INFO_PICTURE_SEI],
	     count   = info[INFO_RECORD_COUNT];

	if (!IsMainMemory((u32)records) || !IsMainMemory(sei) || count == 0 || count > MAX_RECORDS) {
		return;
	}

	memset((void *)sei, 0, count * PICTURE_SEI_SIZE);

	for (u32 i = 0; i < count; i++) {
		u32 *record = &records[i * RECORD_WORDS];

		record[RECORD_SEI]        = sei + i * PICTURE_SEI_SIZE;
		record[RECORD_SEI_SECOND] = sei + i * PICTURE_SEI_SIZE + ME_AVC_SEI_SIZE;
	}
}

/* Fill in what the host left out of a decode that went well. */
static void MeAvcCompleteDecode(u32 *info, int kind)
{
	u32 *detail  = (u32 *)info[INFO_DETAIL],
	    *records = (u32 *)info[INFO_RECORDS],
	    *stream  = (u32 *)info[INFO_STREAM],
	    *crop    = (u32 *)info[INFO_CROP],
	     flags   = info[INFO_FLAGS];
	void *sei    = (void *)info[INFO_SEI];

	MeAvcRestorePictureSei(info);

	if (IsMainMemory((u32)stream) && g_avc_stream.time_scale != 0) {
		stream[STREAM_UNITS_IN_TICK] = g_avc_stream.num_units_in_tick;
		stream[STREAM_TIME_SCALE]    = g_avc_stream.time_scale;
	}

	if ((flags & ME_DECODE_WITH_SEI) && IsMainMemory((u32)sei)) {
		memset(sei, 0, ME_AVC_SEI_SIZE);
	}

	if (!IsMainMemory((u32)detail)) {
		return;
	}

	if ((flags & ME_DECODE_WITH_CROP) && IsMainMemory((u32)crop)) {
		for (int i = 0; i < 4; i++) {
			crop[i] = detail[DETAIL_CROP_LEFT + i];
		}
	}

	if (kind == AVC_AU_SECOND_FIELD) {
		g_pairs_decoded++;

		if (detail[DETAIL_PICTURES] != 0) {
			g_pairs_shown++;
		}
	}

	if (detail[DETAIL_PICTURES] == 0 || !IsMainMemory((u32)records)) {
		return;
	}

	/* The first field of a frame: its picture comes with the second */
	if (kind == AVC_AU_FIRST_FIELD) {
		if (records[RECORD_FIRST_PICTURE] != 0) {
			g_first_picture_held = 1;
		}

		detail[DETAIL_PICTURES] = 0;
		return;
	}

	if (g_first_picture_held) {
		records[RECORD_FIRST_PICTURE] = 1;
		g_first_picture_held          = 0;
	}
}

static int sceMeVideoDecodePatched(int codec, u32 *info)
{
	int kind = ClassifyDecode(codec, info);

#ifdef DEBUG
	static int traced;

	if (traced < 8) {
		ME_TRACE("video decode codec=%d es=%08lX size=%lu kind=%d ...\n",
		         codec, info[INFO_ES], info[INFO_ES_SIZE], kind);
	}
#endif

	int res = (codec == ME_CODEC_MPEG4) ? MeMpeg4Unsupported("decode")
	                                    : g_me_video_decode(codec, info);

#ifdef DEBUG
	if (res != 0 || traced < 8) {
		const u32 *detail = (const u32 *)info[INFO_DETAIL];

		traced++;
		ME_TRACE("video decode codec=%d -> %d err=%08lX pictures=%lu\n", codec, res, info[INFO_ERROR],
		         (codec == ME_CODEC_AVC && detail != NULL) ? detail[DETAIL_PICTURES] : 0);
	}
#endif

	if (codec == ME_CODEC_AVC && res == 0) {
		MeAvcCompleteDecode(info, kind);
	}

	return res;
}

/*
 * Report the last frame of a stream of field pairs, which the stop got out
 * of the decoder.  The host has described it like any picture, all but for
 * the count.
 */
static void MeAvcReportLastPicture(u32 *info)
{
	u32 *detail = (u32 *)info[INFO_DETAIL];

	if (!IsMainMemory((u32)detail) || detail[DETAIL_PICTURES] != 0) {
		return;
	}

	detail[DETAIL_PICTURES] = 1;
}

static int sceMeVideoStopPatched(int codec, u32 *info)
{
	int res = (codec == ME_CODEC_MPEG4) ? MeMpeg4Unsupported("stop")
	                                    : g_me_video_stop(codec, info);

	if (codec == ME_CODEC_AVC) {
		int owed = (g_pairs_decoded > g_pairs_shown);

		AvcResetPairing(&g_avc_stream);

		g_first_picture_held = 0;
		g_pairs_decoded      = 0;
		g_pairs_shown        = 0;

		if (res == 0) {
			if (owed) {
				MeAvcReportLastPicture(info);
			}

			MeAvcRestorePictureSei(info);
		}

		ME_TRACE("video stop   last picture owed=%d\n", owed);
	}

	ME_TRACE("video stop   codec=%d -> %d err=%08lX\n", codec, res, info[INFO_ERROR]);
	return res;
}

static int MeVideoCmd(int codec, int cmd, u32 *info)
{
	if (info[INFO_VERSION] > ME_INFO_VERSION) {
		return -2;
	}

	if (codec == ME_CODEC_MPEG4 && (cmd == ME_CMD_SCAN_HEADER || cmd == ME_CMD_GET_VERSION)) {
		return MeMpeg4Unsupported("cmd");
	}

	if (codec == ME_CODEC_AVC) {
		switch (cmd) {
			case ME_CMD_SET_MEMORY:
				return MeAvcSetMemory(codec, cmd, info);

			case ME_CMD_GET_SEI:
				return MeAvcGetSei(info);

			case ME_CMD_GET_CROP:
				return MeAvcGetFrameCrop(info);
		}
	}

	return g_me_video_cmd(codec, cmd, info);
}

static int sceMeVideoCmdPatched(int codec, int cmd, u32 *info)
{
	int res = MeVideoCmd(codec, cmd, info);

	ME_TRACE("video cmd    codec=%d cmd=%d -> %d err=%08lX\n", codec, cmd, res, info[INFO_ERROR]);
	return res;
}

////////////////////////////////////////////////////////////////////////////////
// Audio
////////////////////////////////////////////////////////////////////////////////

#define ME_AUDIO_LIBRARY     "sceMeAudio_driver"

#define NID_ME_AUDIO_MEMSIZE 0x81956A0B
#define NID_ME_AUDIO_INIT    0x6AD33F60
#define NID_ME_AUDIO_INIT2   0xB57F033A
#define NID_ME_AUDIO_DECODE  0x9A9E21EE
#define NID_ME_AUDIO_CMD     0xC300D466

#define ME_CODEC_AT3PLUS     0x1000

/* The words of an audio codec block */
#define AUDIO_INFO_ERROR     2
#define AUDIO_INFO_WORK      3
#define AUDIO_INFO_ES        6
#define AUDIO_INFO_ES_USED   7
#define AUDIO_INFO_PCM       8
#define AUDIO_INFO_PCM_SIZE  9
#define AUDIO_INFO_HEADER    10
#define AUDIO_INFO_VSH_MODE  14

typedef int (*MeAudioFn)(u32 codec, u32 *info);
typedef int (*MeAudioCmdFn)(u32 codec, u32 cmd, u32 *info);

static MeAudioFn g_me_audio_decode;

#ifdef DEBUG

/* A few decodes are traced after every init of a codec: AT3+ 0x1000, AT3 0x1001, MP3 0x1002, ... */
#define AUDIO_TRACED_DECODES 4

static int g_audio_traced[8];

#endif

/*
 * The mpeg library of the XMB (mpeg_vsh) sets a word of the ATRAC3plus
 * block which the one games use leaves clear.  The host hands it to the
 * Vita's decoder, which decodes nothing while it is set, and then reports
 * the decode as done: the UMD Video player went on to play buffers nobody
 * had filled, over and over.  With the word clear the stream is decoded
 * like a game's.
 */
static int sceMeAudioDecodePatched(u32 codec, u32 *info)
{
	if (codec == ME_CODEC_AT3PLUS) {
		info[AUDIO_INFO_VSH_MODE] = 0;
	}

#ifdef DEBUG
	int *traced = &g_audio_traced[codec & 7];

	if (*traced < AUDIO_TRACED_DECODES) {
		ME_TRACE("audio decode codec=%04lX work=%08lX es=%08lX pcm=%08lX ...\n",
		         codec, info[AUDIO_INFO_WORK], info[AUDIO_INFO_ES], info[AUDIO_INFO_PCM]);
	}
#endif

	int res = g_me_audio_decode(codec, info);

#ifdef DEBUG
	if (res != 0 || *traced < AUDIO_TRACED_DECODES) {
		const s16 *pcm = (const s16 *)info[AUDIO_INFO_PCM];

		(*traced)++;
		ME_TRACE("audio decode codec=%04lX -> %d err=%08lX used=%lu out=%lu\n",
		         codec, res, info[AUDIO_INFO_ERROR], info[AUDIO_INFO_ES_USED], info[AUDIO_INFO_PCM_SIZE]);

		if (res == 0 && IsMainMemory((u32)pcm)) {
			ME_TRACE("audio decode pcm [%d %d %d %d %d %d %d %d]\n",
			         pcm[512], pcm[513], pcm[514], pcm[515], pcm[516], pcm[517], pcm[518], pcm[519]);
		}
	}
#endif

	return res;
}

#ifdef DEBUG

static MeAudioFn    g_me_audio_memsize;
static MeAudioFn    g_me_audio_init;
static MeAudioFn    g_me_audio_init2;
static MeAudioCmdFn g_me_audio_cmd;

static int sceMeAudioMemSizeTrace(u32 codec, u32 *info)
{
	int res = g_me_audio_memsize(codec, info);

	ME_TRACE("audio memsize codec=%04lX -> %d err=%08lX need=%08lX\n", codec, res, info[AUDIO_INFO_ERROR], info[4]);
	return res;
}

static int sceMeAudioInitTrace(u32 codec, u32 *info)
{
	ME_TRACE("audio init   codec=%04lX work=%08lX header=%08lX words %08lX %08lX %08lX %08lX ...\n",
	         codec, info[AUDIO_INFO_WORK], info[AUDIO_INFO_HEADER], info[11], info[12], info[13], info[14]);

	int res = g_me_audio_init(codec, info);

	g_audio_traced[codec & 7] = 0;

	ME_TRACE("audio init   codec=%04lX -> %d err=%08lX\n", codec, res, info[AUDIO_INFO_ERROR]);
	return res;
}

static int sceMeAudioInit2Trace(u32 codec, u32 *info)
{
	int res = g_me_audio_init2(codec, info);

	ME_TRACE("audio init2  codec=%04lX -> %d err=%08lX\n", codec, res, info[AUDIO_INFO_ERROR]);
	return res;
}

static int sceMeAudioCmdTrace(u32 codec, u32 cmd, u32 *info)
{
	int res = g_me_audio_cmd(codec, cmd, info);

	ME_TRACE("audio cmd    codec=%04lX cmd=%lu -> %d err=%08lX\n", codec, cmd, res, info[AUDIO_INFO_ERROR]);
	return res;
}

static void TraceMeAudioImports(SceModule *mod)
{
	g_me_audio_memsize = (MeAudioFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_AUDIO_LIBRARY, NID_ME_AUDIO_MEMSIZE);
	g_me_audio_init    = (MeAudioFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_AUDIO_LIBRARY, NID_ME_AUDIO_INIT);
	g_me_audio_init2   = (MeAudioFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_AUDIO_LIBRARY, NID_ME_AUDIO_INIT2);
	g_me_audio_cmd     = (MeAudioCmdFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_AUDIO_LIBRARY, NID_ME_AUDIO_CMD);

	if (!g_me_audio_memsize || !g_me_audio_init || !g_me_audio_init2 || !g_me_audio_cmd) {
		ME_TRACE("%s: audio exports not found\n", __func__);
		return;
	}

	sctrlHookImportByNID(mod, ME_AUDIO_LIBRARY, NID_ME_AUDIO_MEMSIZE, sceMeAudioMemSizeTrace);
	sctrlHookImportByNID(mod, ME_AUDIO_LIBRARY, NID_ME_AUDIO_INIT,    sceMeAudioInitTrace);
	sctrlHookImportByNID(mod, ME_AUDIO_LIBRARY, NID_ME_AUDIO_INIT2,   sceMeAudioInit2Trace);
	sctrlHookImportByNID(mod, ME_AUDIO_LIBRARY, NID_ME_AUDIO_CMD,     sceMeAudioCmdTrace);
}

#endif

/* avcodec is the one module that decodes audio through the ME. */
static void PatchMeAudioImports(SceModule *mod)
{
	if (g_me_audio_decode == NULL) {
		g_me_audio_decode = (MeAudioFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_AUDIO_LIBRARY, NID_ME_AUDIO_DECODE);
	}

	if (g_me_audio_decode == NULL) {
		logmsg("[ERROR]: %s: %s audio decode not found\n", __func__, ME_WRAPPER_MODULE);
		return;
	}

	sctrlHookImportByNID(mod, ME_AUDIO_LIBRARY, NID_ME_AUDIO_DECODE, sceMeAudioDecodePatched);

#ifdef DEBUG
	TraceMeAudioImports(mod);
#endif
}

static int ResolveMeVideo(void)
{
	if (g_me_video_cmd != NULL) {
		return 0;
	}

	g_me_video_open   = (MeVideoFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_VIDEO_LIBRARY, NID_ME_VIDEO_OPEN);
	g_me_video_init   = (MeVideoFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_VIDEO_LIBRARY, NID_ME_VIDEO_INIT);
	g_me_video_decode = (MeVideoFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_VIDEO_LIBRARY, NID_ME_VIDEO_DECODE);
	g_me_video_stop   = (MeVideoFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_VIDEO_LIBRARY, NID_ME_VIDEO_STOP);
	g_me_video_cmd    = (MeVideoCmdFn)sctrlHENFindFunction(ME_WRAPPER_MODULE, ME_VIDEO_LIBRARY, NID_ME_VIDEO_CMD);

	if (!g_me_video_open || !g_me_video_init || !g_me_video_decode || !g_me_video_stop || !g_me_video_cmd) {
		logmsg("[ERROR]: %s: %s exports not found\n", __func__, ME_WRAPPER_MODULE);
		g_me_video_cmd = NULL;
		return -1;
	}

	return 0;
}

/* Called for every module that imports sceMeVideo_driver (avcodec, videocodec_260). */
void PatchMeVideoImports(SceModule *mod)
{
	if (ResolveMeVideo() < 0) {
		return;
	}

	sctrlHookImportByNID(mod, ME_VIDEO_LIBRARY, NID_ME_VIDEO_OPEN,   sceMeVideoOpenPatched);
	sctrlHookImportByNID(mod, ME_VIDEO_LIBRARY, NID_ME_VIDEO_INIT,   sceMeVideoInitPatched);
	sctrlHookImportByNID(mod, ME_VIDEO_LIBRARY, NID_ME_VIDEO_DECODE, sceMeVideoDecodePatched);
	sctrlHookImportByNID(mod, ME_VIDEO_LIBRARY, NID_ME_VIDEO_STOP,   sceMeVideoStopPatched);
	sctrlHookImportByNID(mod, ME_VIDEO_LIBRARY, NID_ME_VIDEO_CMD,    sceMeVideoCmdPatched);

	PatchMeAudioImports(mod);

	ME_TRACE("%s: hooked %s\n", __func__, mod->modname);

	sctrlFlushCache();
}
