#ifndef BOXV_RESIZE_MODE_H
#define BOXV_RESIZE_MODE_H

#define BOXV_RESIZE_MODE_MAGIC 0x4258524D
#define BOXV_RESIZE_MODE_VERSION 1
#define BOXV_RESIZE_MODE_VALUE L"BoxVResizeMode"

typedef unsigned int BOXV_U32;

typedef struct {
    BOXV_U32 Magic;
    BOXV_U32 Version;
    BOXV_U32 Width;
    BOXV_U32 Height;
    BOXV_U32 BitsPerPixel;
    BOXV_U32 Generation;
} BOXV_RESIZE_MODE;

typedef char BOXV_RESIZE_MODE_SIZE_CHECK[
    sizeof(BOXV_RESIZE_MODE) == 24 ? 1 : -1];

#endif
