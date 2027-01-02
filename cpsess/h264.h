// The video decoder: H.264 as an iPhone sends it for CarPlay.
//
// It knows CABAC, I and P pictures of one slice each, 8x8 transforms, and up to four earlier pictures to predict from.
// It refuses what CarPlay does not use: B pictures, fields, CAVLC, weighted prediction and scaling lists.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#ifndef H264_H
#define H264_H
#include "wince.h"

typedef struct Decoder Decoder;

typedef struct {
    u8 *y, *u, *v;
    int stride, cstride; // from one line to the next: brightness, and each of the two colours
    int w, h;            // always whole blocks of 16x16
    const u8 *uv;        // not NULL: blue and red in turn, stride from one line to the next, instead of u and v
    u32 *ids;            // one number for each block. The same number as before: the same pixels as before
} Picture;

// How much memory a decoder needs for pictures up to this size
u32 h264_need(int w, int h);
// memory: starts at a multiple of 32
Decoder *h264_open(void *memory, int w, int h);
// One NAL unit, without start code. 1: a picture is ready, 0: go on, below 0: an error. After a damaged picture the
// next ones can still be decoded: what was lost is taken from the picture before
int h264_nal(Decoder *d, const u8 *nal, int n);
// 2 from h264_nal: the video chip draws the picture. h264_finish waits for it and makes the rest
int h264_finish(Decoder *d);
int h264_waiting(const Decoder *d);
// so many pictures were finished so far
u32 h264_count(const Decoder *d);

// how much room the two texts have, in bytes
#define CHIP_VALUES_ROOM  (512u << 10)
#define CHIP_VECTORS_ROOM (128u << 10)

// The memory that the video chip can reach, and the chip. The places are counted from the start of that memory
typedef struct {
    u8 *at;
    u32 physical, size;
    void (*draw)(u32 w, u32 h, u32 map, u32 picture);
    int (*wait)(void); // 1: done, 0: it failed for good, -1: it stopped in this picture, but the next one may work
} ChipWork;

u32 h264_chip_need(int w, int h);
void h264_chip(Decoder *d, const ChipWork *work); // NULL: without the chip
// pictures by the chip, pictures that it could not take, blocks compared, wrong ones, the first wrong one; pictures in
// which it stopped, the blocks missing there, and the first one of the last time. 8 numbers
void h264_chip_report(const Decoder *d, u32 *to);
// The last picture as the chip lays it out, NULL without that memory
const Picture *h264_laid(Decoder *d);
// The same picture with blue and red apart
const Picture *h264_planar(Decoder *d);

// The last picture that was ready. It stays as it is until the next one is ready
const Picture *h264_picture(const Decoder *d);

#endif
