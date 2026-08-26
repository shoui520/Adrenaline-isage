#ifndef ADRBUBBLE_H
#define ADRBUBBLE_H

#include <stddef.h>

#define ADRBUBBLE_BOOT_INFO_MAGIC 0x00424241
#define ADRBUBBLE_BOOT_MODE 9

#define ADRENALINE_PSP_CMD_RESTART_BOOTER 7
#define ADRENALINE_PSP_CMD_EXIT_VSH 8

typedef struct {
	int magic;
	int driver;
	int execute;
	int customized;
	int loadstate;
	int psbutton;
	int suspend;
	int cpuspeed;
	int plugins;
	int nonpdrm;
	int highmemory;
	int reserved[5];
	char file_path[256];
} AdrBubbleBootInfo;

_Static_assert(sizeof(AdrBubbleBootInfo) == 0x140, "PSP BootInfo size must remain 0x140");
_Static_assert(offsetof(AdrBubbleBootInfo, file_path) == 0x40, "PSP BootInfo path must remain at 0x40");

#endif
