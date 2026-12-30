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
    u32 *ids;            // one number for each block. The same number as before: the same pixels as before
} Picture;

// How much memory a decoder needs for pictures up to this size
u32 h264_need(int w, int h);
// memory: starts at a multiple of 32
Decoder *h264_open(void *memory, int w, int h);
// One NAL unit, without start code. 1: a picture is ready, 0: go on, below 0: an error. After a damaged picture the next
// ones can still be decoded: what was lost is taken from the picture before
int h264_nal(Decoder *d, const u8 *nal, int n);
// The last picture that was ready. It stays as it is until the next one is ready
const Picture *h264_picture(const Decoder *d);

#endif
