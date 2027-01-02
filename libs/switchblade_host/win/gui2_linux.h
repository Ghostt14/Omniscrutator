// Windows-side subset of libs/gui2/linux/gui2_linux.h. The full header reaches outside its
// package with relative includes, which the package manifest disallows; the icon slice only
// needs the atlas size, icon-kind tags and the shared GPU struct headers.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "../../ui/mac/ui_types.h"
#include "../../ui/mac/ui_abi.h"
#include "switchblade_abi.h"

typedef struct Gui2LinuxText Gui2LinuxText;
typedef struct Gui2LinuxIcon Gui2LinuxIcon;
typedef struct Gui2LinuxGpu Gui2LinuxGpu;

#define GUI2_LINUX_GLYPH_ATLAS_DIM 2048u
#define GUI2_LINUX_ICON_ATLAS_DIM  2048u
#define GUI2_RUN_OV                128u

#define GUI2_ICON_SF_SYMBOL   0u
#define GUI2_ICON_FILE_PATH   1u
#define GUI2_ICON_EMOJI       2u
#define GUI2_ICON_PREWARM     3u
#define GUI2_ICON_FOLDER      4u
#define GUI2_ICON_EXT         5u
#define GUI2_ICON_CAMERA_FEED 6u
#define GUI2_ICON_IMAGE_FILE  7u
#define GUI2_ICON_FAVICON     8u
#define GUI2_ICON_THUMB       9u
