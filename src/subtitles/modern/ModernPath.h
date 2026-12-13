/*
 * Copyright (C) 2009 Grigori Goronzy <greg@geekmind.org>
 *
 * This file is part of libass.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { int32_t x, y; } ASS_Vector;
typedef struct { double x, y; } ASS_DVector;
typedef struct { int32_t x_min, y_min, x_max, y_max; } ASS_Rect;
typedef struct {
    size_t n_points, max_points, n_segments, max_segments;
    ASS_Vector *points;
    char *segments;
} ASS_Outline;
enum { OUTLINE_LINE_SEGMENT=1, OUTLINE_COUNT_MASK=3, OUTLINE_CONTOUR_END=4 };
typedef enum { DRAWING_LEGACY, DRAWING_CLIP, DRAWING_MODERN, DRAWING_KNOCKOUT } ASS_DrawingMode;
bool ass_drawing_has_extended_curves(const char *, size_t);
bool ass_drawing_parse_extended(ASS_Outline *, ASS_Rect *, const char *, ASS_DrawingMode);
void ass_outline_free(ASS_Outline *);
#ifdef __cplusplus
}
#endif
