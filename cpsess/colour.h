// A decoded picture in the 16 bit colours of the screen, one block of 16x16 pixels at a time.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#ifndef COLOUR_H
#define COLOUR_H
#include "h264.h"

void colour_start(void);
// x, y: which block. screen: where pixel 0, 0 of the whole picture goes, line: bytes from one line of it to the next
void colour_block(const Picture *p, int x, int y, void *screen, int line);

#endif
