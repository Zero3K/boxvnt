#ifndef BOXV_RESIZE_MODE_H
#define BOXV_RESIZE_MODE_H

#define BOXV_RESIZE_MODE_MAGIC 0x4258524D
#define BOXV_RESIZE_MODE_VERSION 1
#define BOXV_RESIZE_MODE_VALUE L"BoxVResizeMode"

typedef struct {
    unsigned long Magic;
    unsigned long Version;
    unsigned long Width;
    unsigned long Height;
    unsigned long BitsPerPixel;
    unsigned long Generation;
} BOXV_RESIZE_MODE;

#endif
