#ifndef BOXV_RESIZE_PROTOCOL_H
#define BOXV_RESIZE_PROTOCOL_H

#include "resize_mode.h"

#define BOXV_IOCTL_QUERY_RESIZE 0x00226000UL

typedef struct {
    BOXV_U32 Width;
    BOXV_U32 Height;
    BOXV_U32 BitsPerPixel;
    BOXV_U32 Display;
} BOXV_HOST_MODE;

typedef char BOXV_HOST_MODE_SIZE_CHECK[
    sizeof(BOXV_HOST_MODE) == 16 ? 1 : -1];

#endif
