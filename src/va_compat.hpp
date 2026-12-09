#pragma once

#include <va/va.h>

// Older libva headers omit the name for this VAPictureH264::flags ABI bit.
#ifndef VA_PICTURE_H264_NON_EXISTING
#define VA_PICTURE_H264_NON_EXISTING 0x00000020
#endif
