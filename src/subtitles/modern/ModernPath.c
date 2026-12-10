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

/* Extended ASS drawing parser from Mangetsu 3dd75989777746af40eeab793cf37df2a54a2850.
 * The adapter supplies outline storage and the platform's aligned allocator.
 */
#include "ModernPath.h"
#include <assert.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <malloc.h>
#endif
#include "tess/Include/tesselator.h"
#include "tess/Source/tess_alignment.h"

#define FFMIN(a,b) ((a)<(b)?(a):(b))
#define FFMAX(a,b) ((a)>(b)?(a):(b))
#define FFMINMAX(v,lo,hi) FFMIN(FFMAX(v,lo),hi)
#define ASS_PI 3.14159265358979323846
#define ass_lrint lrint
#define ass_isnan isnan
#define ASS_EXTENDED_DRAWING_MAX_BYTES (1024 * 1024)
#define OUTLINE_MAX ((((int32_t) 1) << 28) - 1)

static void *ass_aligned_alloc(size_t alignment, size_t size, bool clear)
{
#ifdef _WIN32
    void *data = _aligned_malloc(size, alignment);
#else
    void *data = aligned_alloc(alignment, (size + alignment - 1) & ~(alignment - 1));
#endif
    if (data && clear) memset(data, 0, size);
    return data;
}

static void ass_aligned_free(void *data)
{
#ifdef _WIN32
    _aligned_free(data);
#else
    free(data);
#endif
}

static void ass_outline_clear(ASS_Outline *outline)
{
    memset(outline, 0, sizeof(*outline));
}

void ass_outline_free(ASS_Outline *outline)
{
    free(outline->points);
    free(outline->segments);
    ass_outline_clear(outline);
}

static bool ass_outline_alloc(ASS_Outline *outline, size_t points, size_t segments)
{
    outline->points = malloc(points * sizeof(*outline->points));
    outline->segments = malloc(segments);
    if (!outline->points || !outline->segments) {
        ass_outline_free(outline);
        return false;
    }
    outline->max_points = points;
    outline->max_segments = segments;
    return true;
}

static bool ass_outline_add_segment(ASS_Outline *outline, char type)
{
    if (outline->n_segments == outline->max_segments) {
        size_t capacity = outline->max_segments * 2;
        char *data = realloc(outline->segments, capacity);
        if (!data) return false;
        outline->segments = data;
        outline->max_segments = capacity;
    }
    outline->segments[outline->n_segments++] = type;
    return true;
}

static bool ass_outline_add_point(ASS_Outline *outline, ASS_Vector point, char type)
{
    if (abs(point.x) > OUTLINE_MAX || abs(point.y) > OUTLINE_MAX) return false;
    if (outline->n_points == outline->max_points) {
        size_t capacity = outline->max_points * 2;
        ASS_Vector *data = realloc(outline->points, capacity * sizeof(*data));
        if (!data) return false;
        outline->points = data;
        outline->max_points = capacity;
    }
    outline->points[outline->n_points++] = point;
    return !type || ass_outline_add_segment(outline, type);
}

static void ass_outline_close_contour(ASS_Outline *outline)
{
    outline->segments[outline->n_segments - 1] |= OUTLINE_CONTOUR_END;
}

static void ass_outline_add_rect(ASS_Outline *outline, int x0, int y0, int x1, int y1)
{
    ass_outline_add_point(outline, (ASS_Vector){x0,y0}, 1);
    ass_outline_add_point(outline, (ASS_Vector){x1,y0}, 1);
    ass_outline_add_point(outline, (ASS_Vector){x1,y1}, 1);
    ass_outline_add_point(outline, (ASS_Vector){x0,y1}, 1);
    ass_outline_close_contour(outline);
}

static void rectangle_reset(ASS_Rect *rect)
{
    *rect = (ASS_Rect){ INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN };
}

static void rectangle_update(ASS_Rect *rect, int x0, int y0, int x1, int y1)
{
    rect->x_min = FFMIN(rect->x_min, x0);
    rect->y_min = FFMIN(rect->y_min, y0);
    rect->x_max = FFMAX(rect->x_max, x1);
    rect->y_max = FFMAX(rect->y_max, y1);
}

/*
 * Copyright (c) 1988-1993 The Regents of the University of California.
 * Copyright (c) 1994 Sun Microsystems, Inc.
 * Copyright (c) 2016 Oleg Oshmyan <chortos@inbox.lv>
 *
 * Permission to use, copy, modify, and distribute this
 * software and its documentation for any purpose and without
 * fee is hereby granted, provided that the above copyright
 * notice appear in all copies.  The University of California
 * makes no representations about the suitability of this
 * software for any purpose.  It is provided "as is" without
 * express or implied warranty.
 *
 */


#include <stdlib.h>
#include <float.h>
#include <errno.h>
#include <stddef.h>
#define ass_isdigit(c) ((c) >= '0' && (c) <= '9')
#define ass_isspace(c) ((c) == ' ' || ((c) >= '\t' && (c) <= '\r'))

static
const size_t maxExponent = 511; /* Largest possible base 10 exponent.  Any
                                 * exponent larger than this will already
                                 * produce underflow or overflow, so there's
                                 * no need to worry about additional digits.
                                 */

static
const double powersOf10[] = {   /* Table giving binary powers of 10.  Entry */
    10.,                        /* is 10^2^i.  Used to convert decimal */
    100.,                       /* exponents into floating-point numbers. */
    1.0e4,
    1.0e8,
    1.0e16,
    1.0e32,
    1.0e64,
    1.0e128,
    1.0e256
};

static
const double negPowOf10[] = {   /* Table giving negative binary powers */
    0.1,                        /* of 10.  Entry is 10^-2^i. */
    0.01,                       /* Used to convert decimal exponents */
    1.0e-4,                     /* into floating-point numbers. */
    1.0e-8,
    1.0e-16,
    1.0e-32,
    1.0e-64,
    1.0e-128,
    1.0e-256
};

/*
 *----------------------------------------------------------------------
 *
 * strtod --
 *
 * This procedure converts a floating-point number from an ASCII
 * decimal representation to internal double-precision format.
 *
 * Results:
 * The return value is the double-precision floating-point
 * representation of the characters in string.  If endPtr isn't
 * NULL, then *endPtr is filled in with the address of the
 * next character after the last one that was part of the
 * floating-point number.
 *
 * Side effects:
 * None.
 *
 *----------------------------------------------------------------------
 */

static double
ass_strtod(
    const char *string,     /* A decimal ASCII floating-point number,
                             * optionally preceded by white space.
                             * Must have form "-I.FE-X", where I is the
                             * integer part of the mantissa, F is the
                             * fractional part of the mantissa, and X
                             * is the exponent.  Either of the signs
                             * may be "+", "-", or omitted.  Either I
                             * or F may be omitted, or both.  The decimal
                             * point isn't necessary unless F is present.
                             * The "E" may actually be an "e".  E and X
                             * may both be omitted (but not just one).
                             */
    char **endPtr           /* If non-NULL, store terminating character's
                             * address here. */
    )
{
    int sign, fracExpSign, expSign;
    double fraction, dblExp;
    const double *d;
    register const char *p;
    register int c;
    size_t exp = 0;         /* Exponent read from "EX" field. */
    size_t fracExp;         /* Exponent that derives from the fractional
                             * part.  Under normal circumstatnces, it is
                             * the negative of the number of digits in F.
                             * However, if I is very long, the last digits
                             * of I get dropped (otherwise a long I with a
                             * large negative exponent could cause an
                             * unnecessary overflow on I alone).  In this
                             * case, fracExp is incremented one for each
                             * dropped digit. */
    size_t mantSize;    /* Number of digits in mantissa. */
    size_t decPt;       /* Number of mantissa digits BEFORE decimal
                         * point. */
    size_t leadZeros;   /* Number of leading zeros in mantissa. */
    const char *pExp;       /* Temporarily holds location of exponent
                             * in string. */

    /*
     * Strip off leading blanks and check for a sign.
     */

    p = string;
    while (ass_isspace(*p)) {
        p += 1;
    }
    if (*p == '-') {
        sign = 1;
        p += 1;
    } else {
        if (*p == '+') {
            p += 1;
        }
        sign = 0;
    }

    /*
     * Count the number of digits in the mantissa (including the decimal
     * point), and also locate the decimal point.
     */

    decPt = -1;
    leadZeros = -1;
    for (mantSize = 0; ; mantSize += 1)
    {
        c = *p;
        if (!ass_isdigit(c)) {
            if ((c != '.') || (decPt != (size_t) -1)) {
                break;
            }
            decPt = mantSize;
        } else if ((c != '0') && (leadZeros == (size_t) -1)) {
            leadZeros = mantSize;
        }
        p += 1;
    }

    /*
     * Now suck up the digits in the mantissa.  Use two integers to
     * collect 9 digits each (this is faster than using floating-point).
     * If the mantissa has more than 18 digits, ignore the extras, since
     * they can't affect the value anyway.
     */

    if (leadZeros == (size_t) -1) {
        leadZeros = mantSize;
    }
    pExp  = p;
    p -= mantSize - leadZeros;
    if (decPt == (size_t) -1) {
        decPt = mantSize;
    } else {
        mantSize -= 1;      /* One of the digits was the point. */
        if (decPt < leadZeros) {
            leadZeros -= 1;
        }
    }
    if (mantSize - leadZeros > 18) {
        mantSize = leadZeros + 18;
    }
    if (decPt < mantSize) {
        fracExpSign = 1;
        fracExp = mantSize - decPt;
    } else {
        fracExpSign = 0;
        fracExp = decPt - mantSize;
    }
    if (mantSize == 0) {
        fraction = 0.0;
        p = string;
        goto done;
    } else {
        int frac1, frac2, m;
        mantSize -= leadZeros;
        m = mantSize;
        frac1 = 0;
        for ( ; m > 9; m -= 1)
        {
            c = *p;
            p += 1;
            if (c == '.') {
                c = *p;
                p += 1;
            }
            frac1 = 10*frac1 + (c - '0');
        }
        frac2 = 0;
        for (; m > 0; m -= 1)
        {
            c = *p;
            p += 1;
            if (c == '.') {
                c = *p;
                p += 1;
            }
            frac2 = 10*frac2 + (c - '0');
        }
        fraction = (1.0e9 * frac1) + frac2;
    }

    /*
     * Skim off the exponent.
     */

    p = pExp;
    if ((*p == 'E') || (*p == 'e')) {
        size_t expLimit;    /* If exp > expLimit, appending another digit
                             * to exp is guaranteed to make it too large.
                             * If exp == expLimit, this may depend on
                             * the exact digit, but in any case exp with
                             * the digit appended and fracExp added will
                             * still fit in size_t, even if it does
                             * exceed maxExponent. */
        int expWraparound = 0;
        p += 1;
        if (*p == '-') {
            expSign = 1;
            p += 1;
        } else {
            if (*p == '+') {
                p += 1;
            }
            expSign = 0;
        }
        if (expSign == fracExpSign) {
            if (maxExponent < fracExp) {
                expLimit = 0;
            } else {
                expLimit = (maxExponent - fracExp) / 10;
            }
        } else {
            expLimit = fracExp / 10 + (fracExp % 10 + maxExponent) / 10;
        }
        while (ass_isdigit(*p)) {
            if ((exp > expLimit) || expWraparound) {
                do {
                    p += 1;
                } while (ass_isdigit(*p));
                goto expOverflow;
            } else if (exp > ((size_t) -1 - (*p - '0')) / 10) {
                expWraparound = 1;
            }
            exp = exp * 10u + (*p - '0');
            p += 1;
        }
        if (expSign == fracExpSign) {
            exp = fracExp + exp;
        } else if ((fracExp <= exp) || expWraparound) {
            exp = exp - fracExp;
        } else {
            exp = fracExp - exp;
            expSign = fracExpSign;
        }
    } else {
        exp = fracExp;
        expSign = fracExpSign;
    }

    /*
     * Generate a floating-point number that represents the exponent.
     * Do this by processing the exponent one bit at a time to combine
     * many powers of 2 of 10. Then combine the exponent with the
     * fraction.
     */

    if (exp > maxExponent) {
expOverflow:
        exp = maxExponent;
        if (fraction != 0.0) {
            errno = ERANGE;
        }
    }
    /* Prefer positive powers of 10 for increased precision, especially
     * for small powers that are represented exactly in floating-point. */
    if ((exp <= DBL_MAX_10_EXP) || !expSign) {
        d = powersOf10;
    } else {
        /* The floating-point format supports more negative exponents
         * than positive, or perhaps the result is a subnormal number. */
        if (exp > -DBL_MIN_10_EXP) {
            /* The result might be a valid subnormal number, but the
             * exponent underflows.  Tweak fraction so that it is below
             * 1.0 first, so that if the exponent still underflows after
             * that, the result is sure to underflow as well. */
            exp -= mantSize;
            dblExp = 1.0;
            for (d = powersOf10; mantSize != 0; mantSize >>= 1, d += 1) {
                if (mantSize & 01) {
                    dblExp *= *d;
                }
            }
            fraction /= dblExp;
        }
        d = negPowOf10;
        expSign = 0;
    }
    dblExp = 1.0;
    for (; exp != 0; exp >>= 1, d += 1) {
        if (exp & 01) {
            dblExp *= *d;
        }
    }
    if (expSign) {
        fraction /= dblExp;
    } else {
        fraction *= dblExp;
    }

done:
    if (endPtr != NULL) {
        *endPtr = (char *) p;
    }

    if (sign) {
        return -fraction;
    }
    return fraction;
}

static bool mystrtod(char **cursor, double *value)
{
    char *start = *cursor;
    *value = ass_strtod(start, cursor);
    return *cursor != start;
}

static void spline_to_cubic(ASS_Vector p[4])
{
    int x01 = (p[1].x - p[0].x) / 3;
    int y01 = (p[1].y - p[0].y) / 3;
    int x12 = (p[2].x - p[1].x) / 3;
    int y12 = (p[2].y - p[1].y) / 3;
    int x23 = (p[3].x - p[2].x) / 3;
    int y23 = (p[3].y - p[2].y) / 3;

    p[0].x = p[1].x + ((x12 - x01) >> 1);
    p[0].y = p[1].y + ((y12 - y01) >> 1);
    p[3].x = p[2].x + ((x23 - x12) >> 1);
    p[3].y = p[2].y + ((y23 - y12) >> 1);
    p[1].x += x12;
    p[1].y += y12;
    p[2].x -= x12;
    p[2].y -= y12;
}

enum { PATH_ADD, PATH_HOLE, PATH_KNOCKOUT, PATH_OPERATIONS };

/* Limits apply only to the extended syntax. Bound both source work and
 * expansion into curves before handing any coordinates to the stroker. */
#define PATH_MAX_POINTS 65536
#define PATH_COORD_LIMIT (OUTLINE_MAX / 4)

typedef struct {
    ASS_Outline outline[PATH_OPERATIONS];
    int operation;
    bool moved, started, spline;
    ASS_Vector pen, current, spline_first[3], spline_last[3];
    size_t points;
} DrawingPath;

static bool close_path(DrawingPath *path)
{
    if (!path->started)
        return true;
    ASS_Outline *outline = &path->outline[path->operation];
    if (!ass_outline_add_segment(outline, OUTLINE_LINE_SEGMENT))
        return false;
    ass_outline_close_contour(outline);
    path->started = false;
    return true;
}

/* points excludes the current point and includes the destination. */
static bool emit_path_segment(DrawingPath *path, const ASS_Vector *points, int order)
{
    ASS_Outline *outline = &path->outline[path->operation];
    path->points += order + !path->started;
    if (path->points > PATH_MAX_POINTS)
        return false;
    if (!outline->max_points && !ass_outline_alloc(outline, 16, 16))
        return false;
    if (!path->started &&
            !ass_outline_add_point(outline, path->pen, 0))
        return false;
    for (int i = 0; i < order; i++)
        if (!ass_outline_add_point(outline, points[i], i == order - 1 ? order : 0))
            return false;
    path->started = true;
    path->current = points[order - 1];
    path->pen = path->current;
    return true;
}

static bool spline_point(DrawingPath *path, ASS_Vector point)
{
    ASS_Vector cubic[4] = {
        path->spline_last[0], path->spline_last[1], path->spline_last[2], point
    };
    path->spline_last[0] = path->spline_last[1];
    path->spline_last[1] = path->spline_last[2];
    path->spline_last[2] = point;
    spline_to_cubic(cubic);
    if (!path->started)
        path->pen = cubic[0];
    return emit_path_segment(path, cubic + 1, 3);
}

static bool quantize_path_point(ASS_Vector *point, double x, double y)
{
    if (!(fabs(x) <= OUTLINE_MAX && fabs(y) <= OUTLINE_MAX))
        return false;
    *point = (ASS_Vector) { ass_lrint(x), ass_lrint(y) };
    return true;
}

/* SVG endpoint-to-center conversion in d6, followed by cubic segments
 * spanning at most 45 degrees. Use the input endpoint for the final join. */
static bool arc_path(DrawingPath *path, const double v[7], ASS_Vector end)
{
    ASS_Vector start = path->started ? path->current : path->pen;
    if (start.x == end.x && start.y == end.y)
        return true;
    double rx = fabs(v[0]) * 64, ry = fabs(v[1]) * 64;
    if (!rx || !ry)
        return emit_path_segment(path, &end, 1);
    double angle = remainder(v[2], 360) * (ASS_PI / 180);
    double cs = cos(angle), sn = sin(angle);
    double dx = (start.x - (double) end.x) / 2;
    double dy = (start.y - (double) end.y) / 2;
    double axis = FFMAX(rx, ry);
    double ax = rx / axis, ay = ry / axis;
    if (!ax || !ay)
        return true;
    double lx = (cs * dx + sn * dy) / ax;
    double ly = (cs * dy - sn * dx) / ay;
    double required = hypot(lx, ly);
    if (!(required > 0) || !isfinite(required))
        return true;
    double corrected = FFMAX(axis, required);
    rx = ax * corrected;
    ry = ay * corrected;
    double x = lx / corrected, y = ly / corrected;
    double d = required / corrected;
    double side = v[3] == v[4] ? -1 : 1;
    double factor = side * sqrt(FFMAX(0, 1 - d * d));
    double cx = factor * y / d, cy = -factor * x / d;
    double a = atan2(y - cy, x - cx);
    double b = atan2(-y - cy, -x - cx);
    double sweep = b - a;
    if (v[4] && sweep < 0)
        sweep += 2 * ASS_PI;
    if (!v[4] && sweep > 0)
        sweep -= 2 * ASS_PI;
    int count = FFMAX(1, (int) ceil(fabs(sweep) / (ASS_PI / 4)));
    double step = sweep / count;
    double k = (4.0 / 3) * tan(step / 4);
    double ox = (start.x + (double) end.x) / 2;
    double oy = (start.y + (double) end.y) / 2;
    ASS_Vector curves[8][3];
    for (int i = 0; i < count; i++) {
        double s0 = sin(a), c0 = cos(a);
        a += step;
        double s1 = sin(a), c1 = cos(a);
        double xs[3] = { c0 - k * s0, c1 + k * s1, c1 };
        double ys[3] = { s0 + k * c0, s1 - k * c1, s1 };
        for (int j = 0; j < 3; j++) {
            double u = (cx + xs[j]) * rx, w = (cy + ys[j]) * ry;
            if (!quantize_path_point(&curves[i][j], ox + cs * u - sn * w,
                                     oy + sn * u + cs * w))
                return true; // out-of-range arc, leave the pen intact
        }
    }
    curves[count - 1][2] = end;
    for (int i = 0; i < count; i++)
        if (!emit_path_segment(path, curves[i], 3))
            return false;
    return true;
}

static bool path_letter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool path_command_end(char c)
{
    return !c || c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '+' || c == '-' || c == '.' || (c >= '0' && c <= '9');
}

bool ass_drawing_has_extended_curves(const char *text, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if ((text[i] == 'q' || text[i] == 'a') &&
                (!i || !path_letter(text[i - 1])) &&
                (i + 1 == length || path_command_end(text[i + 1])))
            return true;
    return false;
}

static bool parse_path(DrawingPath *path, const char *text, bool prefixes)
{
    const char *p = text;
    while (*p) {
        if (!path_letter(*p)) {
            p++;
            continue;
        }
        const char *word = p++;
        while (path_letter(*p))
            p++;
        size_t length = p - word;
        int operation = PATH_ADD;
        if (length == 2 && prefixes && (*word == 'h' || *word == 'k')) {
            operation = *word++ == 'h' ? PATH_HOLE : PATH_KNOCKOUT;
            length--;
        }
        if (length != 1 || !path_command_end(*p))
            continue;
        char command = *word;
        bool move = command == 'm' || command == 'n';
        if (!move && (!path->moved || operation != path->operation))
            continue;
        if (command == 'c') {
            if (path->spline)
                for (int i = 0; i < 3; i++)
                    if (!spline_point(path, path->spline_first[i]))
                        return false;
            path->spline = false;
            continue;
        }
        int count;
        switch (command) {
        case 'm': case 'n': case 'l': case 'p': count = 2; break;
        case 'q': count = 4; break;
        case 'b': case 's': count = 6; break;
        case 'a': count = 7; break;
        default: continue;
        }
        if (command != 'p')
            path->spline = false;
        while (*p) {
            double v[7];
            int i;
            for (i = 0; i < count; i++)
                if (!mystrtod((char **) &p, &v[i]) ||
                        !(fabs(v[i]) <= PATH_COORD_LIMIT / 64.0))
                    break;
            if (i != count)
                break;
            int n = command == 'a' ? 1 : count / 2;
            ASS_Vector points[3];
            for (i = 0; i < n; i++) {
                int j = command == 'a' ? 5 : 2 * i;
                points[i] = (ASS_Vector) {
                    ass_lrint(v[j] * 64), ass_lrint(v[j + 1] * 64)
                };
            }
            if (move) {
                if ((command == 'm' || operation != path->operation) &&
                        !close_path(path))
                    return false;
                path->operation = operation;
                path->moved = true;
                path->pen = points[0];
            } else if (command == 'a') {
                if ((v[3] == 0 || v[3] == 1) && (v[4] == 0 || v[4] == 1) &&
                        !arc_path(path, v, points[0]))
                    return false;
            } else if (command == 's') {
                path->spline_first[0] = path->pen;
                path->spline_first[1] = points[0];
                path->spline_first[2] = points[1];
                memcpy(path->spline_last, path->spline_first, sizeof(path->spline_last));
                path->spline = true;
                if (!spline_point(path, points[2]))
                    return false;
                command = 'p';
                count = 2;
            } else if (command == 'p') {
                if (path->spline && !spline_point(path, points[0]))
                    return false;
            } else if (!emit_path_segment(path, points, n)) {
                return false;
            }
        }
    }
    return close_path(path);
}

/* Flatten only paths that enter a Boolean operation. Coordinates are d6;
 * halve with de Casteljau until the controls are within half a d6 unit of
 * the linear parameterization. This also handles cusps and reversals. */
#define BOOLEAN_MAX_POINTS 8192
#define BOOLEAN_MAX_BYTES (32 * 1024 * 1024)

typedef struct tess_block TessBlock;
struct tess_block {
    TessBlock *next, **previous;
    size_t size;
};

/* Both the metadata and the payload start at aligned offsets. */
enum { TESS_BLOCK_HEADER_SIZE = TESS_ALIGN_UP(sizeof(TessBlock), TESS_ALLOC_ALIGNMENT) };

typedef struct {
    jmp_buf oom;
    TessBlock *blocks;
    size_t bytes;
    int count, total;
    TESSreal points[BOOLEAN_MAX_POINTS][2];
} TessWorkspace;

TESS_STATIC_ASSERT(tess_block_alignment, TESS_ALLOC_ALIGNMENT >= TESS_ALIGNOF(TessBlock));
TESS_STATIC_ASSERT(tess_block_payload_alignment,
                   TESS_BLOCK_HEADER_SIZE % TESS_ALLOC_ALIGNMENT == 0);
TESS_STATIC_ASSERT(tess_workspace_alignment,
                   TESS_ALLOC_ALIGNMENT >= TESS_ALIGNOF(TessWorkspace));
TESS_STATIC_ASSERT(tess_workspace_jump_alignment,
                   offsetof(TessWorkspace, oom) % TESS_JUMP_ALIGNMENT == 0);

static void *path_tess_alloc(void *opaque, unsigned size)
{
    TessWorkspace *work = opaque;
    if (size > BOOLEAN_MAX_BYTES - TESS_BLOCK_HEADER_SIZE ||
            (size_t) size + TESS_BLOCK_HEADER_SIZE > BOOLEAN_MAX_BYTES - work->bytes)
        longjmp(work->oom, 1);
    size_t total = (size_t) size + TESS_BLOCK_HEADER_SIZE;
    TessBlock *block = ass_aligned_alloc(TESS_ALLOC_ALIGNMENT, total, false);
    if (!block)
        longjmp(work->oom, 1);
    void *payload = (char *) block + TESS_BLOCK_HEADER_SIZE;
    if (!TESS_IS_ALIGNED(block, TESS_ALLOC_ALIGNMENT) ||
            !TESS_IS_ALIGNED(payload, TESS_ALLOC_ALIGNMENT)) {
        ass_aligned_free(block);
        longjmp(work->oom, 1);
    }
    block->size = size;
    block->previous = &work->blocks;
    block->next = work->blocks;
    if (work->blocks)
        work->blocks->previous = &block->next;
    work->blocks = block;
    work->bytes += total;
    return payload;
}

static void free_path_tess_block(TessWorkspace *work, TessBlock *block)
{
    *block->previous = block->next;
    if (block->next)
        block->next->previous = block->previous;
    work->bytes -= block->size + TESS_BLOCK_HEADER_SIZE;
    ass_aligned_free(block);
}

static void path_tess_free(void *opaque, void *ptr)
{
    if (ptr)
        free_path_tess_block(opaque, (TessBlock *) ((char *) ptr - TESS_BLOCK_HEADER_SIZE));
}

static void *path_tess_realloc(void *opaque, void *ptr, unsigned size)
{
    void *result = path_tess_alloc(opaque, size);
    if (ptr) {
        TessBlock *block = (TessBlock *) ((char *) ptr - TESS_BLOCK_HEADER_SIZE);
        memcpy(result, ptr, FFMIN(size, block->size));
        free_path_tess_block(opaque, block);
    }
    return result;
}

static TESStesselator *new_path_tess(TessWorkspace *work)
{
    TESSalloc allocator = {
        .memalloc = path_tess_alloc, .memrealloc = path_tess_realloc,
        .memfree = path_tess_free, .userData = work,
        .meshEdgeBucketSize = 32, .meshVertexBucketSize = 32,
        .meshFaceBucketSize = 32, .dictNodeBucketSize = 32,
        .regionBucketSize = 32,
    };
    TESStesselator *tess = tessNewTess(&allocator);
    if (!tess)
        longjmp(work->oom, 1);
    return tess;
}

static bool flatten_point(TessWorkspace *work, ASS_DVector p)
{
    if (work->total == BOOLEAN_MAX_POINTS)
        return false;
    /* Use script coordinates in tess2, whose input range is +/- 2^23. */
    work->points[work->count][0] = p.x / 64;
    work->points[work->count++][1] = p.y / 64;
    work->total++;
    return true;
}

static bool flatten_segment(TessWorkspace *work, const ASS_DVector *p, int order)
{
    bool flat = true;
    for (int i = 1; i < order; i++) {
        double t = (double) i / order;
        flat &= fabs(p[i].x - ((1 - t) * p[0].x + t * p[order].x)) <= 0.5 &&
                fabs(p[i].y - ((1 - t) * p[0].y + t * p[order].y)) <= 0.5;
    }
    if (flat)
        return flatten_point(work, p[order]);

    ASS_DVector left[4], right[4], split[4];
    memcpy(split, p, (order + 1) * sizeof(*p));
    left[0] = p[0];
    right[order] = p[order];
    for (int i = 1; i <= order; i++) {
        for (int j = 0; j <= order - i; j++)
            split[j] = (ASS_DVector) {
                (split[j].x + split[j + 1].x) * 0.5,
                (split[j].y + split[j + 1].y) * 0.5,
            };
        left[i] = split[0];
        right[order - i] = split[order - i];
    }
    return flatten_segment(work, left, order) && flatten_segment(work, right, order);
}

static bool tess_boundary(TESStesselator *tess, int winding)
{
    const TESSreal normal[3] = {0, 0, 1};
    return tessTesselate(tess, winding, TESS_BOUNDARY_CONTOURS, 0, 2, normal);
}

static bool transfer_boundary(TESStesselator *dst, TESStesselator *src, bool reverse)
{
    const TESSindex *contours = tessGetElements(src);
    const TESSreal *verts = tessGetVertices(src);
    if (tessGetVertexCount(src) > BOOLEAN_MAX_POINTS)
        return false;
    tessSetOption(dst, TESS_REVERSE_CONTOURS, reverse);
    for (int i = 0; i < tessGetElementCount(src); i++)
        tessAddContour(dst, 2, verts + 2 * contours[2 * i],
                       2 * sizeof(*verts), contours[2 * i + 1]);
    tessSetOption(dst, TESS_REVERSE_CONTOURS, 0);
    return true;
}

static bool tess_add_outline(TessWorkspace *work, TESStesselator *dst,
                             const ASS_Outline *outline, bool union_contours)
{
    const ASS_Vector *points = outline->points, *start = points;
    work->count = 0;
    for (size_t i = 0; i < outline->n_segments; i++) {
        int segment = outline->segments[i];
        int order = segment & OUTLINE_COUNT_MASK;
        bool close = segment & OUTLINE_CONTOUR_END;
        ASS_DVector p[4];
        for (int j = 0; j <= order; j++) {
            const ASS_Vector *v = close && j == order ? start : points + j;
            p[j] = (ASS_DVector) { v->x, v->y };
        }
        if (!work->count && !flatten_point(work, p[0]))
            return false;
        if (!flatten_segment(work, p, order))
            return false;
        points += order;
        if (!close)
            continue;
        if (work->count > 3) {
            if (union_contours) {
                /* Normalize each contour on its own, including contours
                 * with self-intersections and zero signed area. */
                TESStesselator *one = new_path_tess(work);
                tessAddContour(one, 2, work->points, sizeof(work->points[0]),
                               work->count - 1);
                bool ok = tess_boundary(one, TESS_WINDING_NONZERO) &&
                    transfer_boundary(dst, one, false);
                tessDeleteTess(one);
                if (!ok)
                    return false;
            } else {
                tessAddContour(dst, 2, work->points, sizeof(work->points[0]),
                               work->count - 1);
            }
        }
        start = points;
        work->count = 0;
    }
    return true;
}

static bool collinear_join(ASS_Vector a, ASS_Vector b, ASS_Vector c)
{
    int64_t dx = b.x - a.x, dy = b.y - a.y;
    int64_t ex = c.x - b.x, ey = c.y - b.y;
    return dx * ey == dy * ex && dx * ex + dy * ey >= 0;
}

/* The sweep can break a straight boundary at intersections. Remove those
 * extra vertices after quantization so the stroker and rasterizer see the
 * same edges regardless of how many subtractors covered the boundary. */
static bool add_boolean_contour(ASS_Outline *out, const TESSreal *points, int count)
{
    ASS_Vector *start = out->points + out->n_points;
    int n = 0;
    for (int i = 0; i < count; i++) {
        ASS_Vector pt;
        if (!quantize_path_point(&pt, 64 * points[2 * i], 64 * points[2 * i + 1]))
            return false;
        if (n && pt.x == start[n - 1].x && pt.y == start[n - 1].y)
            continue;
        while (n >= 2 && collinear_join(start[n - 2], start[n - 1], pt))
            n--;
        start[n++] = pt;
    }
    int first = 0;
    while (n - first >= 3) {
        if (collinear_join(start[n - 2], start[n - 1], start[first]))
            n--;
        else if (collinear_join(start[n - 1], start[first], start[first + 1]))
            first++;
        else
            break;
    }
    n -= first;
    if (n < 3)
        return true;
    if (first)
        memmove(start, start + first, n * sizeof(*start));
    memset(out->segments + out->n_segments, OUTLINE_LINE_SEGMENT, n);
    out->n_points += n;
    out->n_segments += n;
    ass_outline_close_contour(out);
    return true;
}

static bool drawing_boolean(TessWorkspace *work, ASS_Outline *out,
                            const ASS_Outline *add, const ASS_Outline *subtract)
{
    if (setjmp(work->oom))
        return false;
    TESStesselator *result = new_path_tess(work);
    if (add) {
        TESStesselator *base = new_path_tess(work);
        TESStesselator *holes = new_path_tess(work);
        if (!tess_add_outline(work, base, add, false) ||
                !tess_boundary(base, TESS_WINDING_NONZERO) ||
                !transfer_boundary(result, base, false) ||
                !tess_add_outline(work, holes, subtract, true) ||
                !tess_boundary(holes, TESS_WINDING_POSITIVE) ||
                !transfer_boundary(result, holes, true))
            return false;
    } else if (!tess_add_outline(work, result, subtract, true)) {
        return false;
    }
    if (!tess_boundary(result, TESS_WINDING_POSITIVE))
        return false;
    int n = tessGetVertexCount(result);
    if (!n)
        return true;
    if (n > BOOLEAN_MAX_POINTS || !ass_outline_alloc(out, n, n))
        return false;
    const TESSindex *contours = tessGetElements(result);
    const TESSreal *points = tessGetVertices(result);
    for (int i = 0; i < tessGetElementCount(result); i++) {
        int first = contours[2 * i], count = contours[2 * i + 1];
        if (!add_boolean_contour(out, points + 2 * first, count))
            return false;
    }
    return true;
}

static void curve_extrema(double p[4], int order, int32_t *min, int32_t *max)
{
    double a = order == 3 ? p[3] - 3 * p[2] + 3 * p[1] - p[0] : 0;
    double b = (order == 3 ? 2 : 1) * (p[2] - 2 * p[1] + p[0]);
    double c = p[1] - p[0];
    double roots[2];
    int n = 0;
    if (a) {
        double discriminant = b * b - 4 * a * c;
        if (discriminant >= 0) {
            double q = -0.5 * (b + copysign(sqrt(discriminant), b));
            roots[n++] = q / a;
            if (q)
                roots[n++] = c / q;
        }
    } else if (b) {
        roots[n++] = -c / b;
    }
    for (int i = 0; i < n; i++) {
        double t = roots[i], u = 1 - t;
        if (t <= 0 || t >= 1)
            continue;
        double v = order == 2 ? u * u * p[0] + 2 * u * t * p[1] + t * t * p[2] :
            u * u * u * p[0] + 3 * u * u * t * p[1] + 3 * u * t * t * p[2] + t * t * t * p[3];
        *min = FFMIN(*min, ass_lrint(v));
        *max = FFMAX(*max, ass_lrint(v));
    }
}

static void path_bounds(const ASS_Outline *outline, ASS_Rect *bounds)
{
    rectangle_reset(bounds);
    const ASS_Vector *pt = outline->points, *start = pt;
    for (size_t i = 0; i < outline->n_segments; i++) {
        int seg = outline->segments[i], order = seg & OUTLINE_COUNT_MASK;
        const ASS_Vector *end = seg & OUTLINE_CONTOUR_END ? start : pt + order;
        rectangle_update(bounds, pt->x, pt->y, pt->x, pt->y);
        if (order > 1) {
            double x[4] = { pt[0].x, pt[1].x, end->x, end->x };
            double y[4] = { pt[0].y, pt[1].y, end->y, end->y };
            if (order == 3) {
                x[2] = pt[2].x;
                y[2] = pt[2].y;
            }
            curve_extrema(x, order, &bounds->x_min, &bounds->x_max);
            curve_extrema(y, order, &bounds->y_min, &bounds->y_max);
        }
        pt += order;
        if (seg & OUTLINE_CONTOUR_END)
            start = pt;
    }
    if (!outline->n_segments)
        *bounds = (ASS_Rect) {0};
}

static bool path_is_single_contour(const ASS_Outline *outline)
{
    for (size_t i = 1; i < outline->n_segments; i++)
        if (outline->segments[i - 1] & OUTLINE_CONTOUR_END)
            return false;
    return true;
}

bool ass_drawing_outline_rectangle(const ASS_Outline *outline, ASS_Rect *bounds)
{
    if (outline->n_points != 4 || outline->n_segments != 4 ||
            !path_is_single_contour(outline))
        return false;
    const ASS_Vector *p = outline->points;
    for (int i = 0; i < 4; i++) {
        ASS_Vector a = p[i], b = p[(i + 1) % 4];
        if ((a.x == b.x) == (a.y == b.y))
            return false;
    }
    if ((p[0].x == p[1].x) == (p[1].x == p[2].x) ||
            p[0].x == p[2].x || p[0].y == p[2].y)
        return false;
    *bounds = (ASS_Rect) {
        FFMIN(p[0].x, p[2].x), FFMIN(p[0].y, p[2].y),
        FFMAX(p[0].x, p[2].x), FFMAX(p[0].y, p[2].y),
    };
    return true;
}

static void take_path_outline(ASS_Outline *dst, ASS_Outline *src)
{
    *dst = *src;
    ass_outline_clear(src);
}

bool ass_drawing_parse_extended(ASS_Outline *outline, ASS_Rect *bounds,
                                const char *text, ASS_DrawingMode mode)
{
    if (strlen(text) > ASS_EXTENDED_DRAWING_MAX_BYTES)
        return false;
    DrawingPath path = {0};
    bool ok = parse_path(&path, text, mode != DRAWING_CLIP);
    ASS_Outline *add = &path.outline[PATH_ADD];
    ASS_Outline *sub = &path.outline[mode == DRAWING_KNOCKOUT ? PATH_KNOCKOUT : PATH_HOLE];
    ass_outline_clear(outline);
    ASS_Rect outer, inner;
    if (!ok) {
        // Discard all partial outlines below.
    } else if (mode == DRAWING_KNOCKOUT && path_is_single_contour(sub)) {
        // Nonzero rasterization already normalizes the winding of a single
        // knockout contour. Keep its curves and exact subpixel geometry.
        take_path_outline(outline, sub);
    } else if (mode != DRAWING_KNOCKOUT && (!sub->n_segments || !add->n_segments)) {
        take_path_outline(outline, add);
    } else if (mode == DRAWING_MODERN && ass_drawing_outline_rectangle(add, &outer) &&
            ass_drawing_outline_rectangle(sub, &inner) &&
            outer.x_min < inner.x_min && outer.y_min < inner.y_min &&
            outer.x_max > inner.x_max && outer.y_max > inner.y_max) {
        // An entirely enclosed rectangle has no intersections to resolve.
        ok = ass_outline_alloc(outline, 8, 8);
        if (ok) {
            ass_outline_add_rect(outline, outer.x_min, outer.y_min, outer.x_max, outer.y_max);
            ass_outline_add_rect(outline, inner.x_min, inner.y_max, inner.x_max, inner.y_min);
        }
    } else {
        TessWorkspace *work = ass_aligned_alloc(TESS_ALLOC_ALIGNMENT, sizeof(*work), true);
        ok = false;
        if (work) {
            if (TESS_IS_ALIGNED(work, TESS_ALLOC_ALIGNMENT)) {
                ok = drawing_boolean(work, outline, mode == DRAWING_KNOCKOUT ? NULL : add, sub);
                while (work->blocks)
                    free_path_tess_block(work, work->blocks);
            }
            ass_aligned_free(work);
        }
    }
    for (int i = 0; i < PATH_OPERATIONS; i++)
        ass_outline_free(&path.outline[i]);
    if (!ok) {
        ass_outline_free(outline);
        return false;
    }
    path_bounds(outline, bounds);
    return true;
}
