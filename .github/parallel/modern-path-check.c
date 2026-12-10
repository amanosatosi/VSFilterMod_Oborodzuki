#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/subtitles/modern/ModernPath.h"

static void check(int condition, const char *message)
{
    if (condition) return;
    fprintf(stderr, "%s\n", message);
    exit(1);
}

static int filled(const ASS_Outline *outline, double x, double y)
{
    int winding = 0;
    size_t index = 0, first = 0;
    for (size_t i = 0; i < outline->n_segments; ++i)
    {
        const int segment = outline->segments[i];
        const int order = segment & OUTLINE_COUNT_MASK;
        check(order == 1, "Boolean boundaries should consist of line segments");
        const ASS_Vector a = outline->points[index];
        const ASS_Vector b = outline->points[segment & OUTLINE_CONTOUR_END ? first : index + 1];
        if ((a.y > y) != (b.y > y) && a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y) > x)
            winding += a.y < b.y ? 1 : -1;
        index += order;
        if (segment & OUTLINE_CONTOUR_END) first = index;
    }
    return winding != 0;
}

int main(void)
{
    const char *paths = "m -0.125 0.015625 l 80 0.015625 80 60 -0.125 60 "
        "hm 10 10 hl 35 10 35 40 10 40 hm 30 30 hl 30 50 45 50 45 30 "
        "km 55 10 kl 70 10 70 40 55 40";
    ASS_Outline outline = {0};
    ASS_Rect bounds;
    check(ass_drawing_parse_extended(&outline, &bounds, paths, DRAWING_MODERN), "Modern Boolean parser");
    check(bounds.x_min == -8 && bounds.y_min == 1 && bounds.x_max == 80 * 64, "26.6 bounds");
    check(filled(&outline, 6 * 64, 20 * 64) && !filled(&outline, 33 * 64, 34 * 64) &&
        filled(&outline, 60 * 64, 20 * 64), "Overlapping holes and isolated knockout");
    ass_outline_free(&outline);
    check(ass_drawing_parse_extended(&outline, &bounds, paths, DRAWING_KNOCKOUT), "Knockout parser");
    check(filled(&outline, 60 * 64, 20 * 64) && !filled(&outline, 6 * 64, 20 * 64), "Knockout coverage");
    ass_outline_free(&outline);

    const char *curve = "m 0 0 q 20 40 40 0 a 20 10 0 0 1 0 0";
    check(ass_drawing_has_extended_curves(curve, strlen(curve)), "Detect q/a in vector clips");
    check(ass_drawing_parse_extended(&outline, &bounds, curve, DRAWING_CLIP), "Extended clip parser");
    check(bounds.y_max == 20 * 64, "Quadratic extremum, distinct from its control point");
    int quadratic = 0, cubic = 0;
    for (size_t i = 0; i < outline.n_segments; ++i)
    {
        const int n = outline.segments[i] & OUTLINE_COUNT_MASK;
        quadratic += n == 2;
        cubic += n == 3;
    }
    check(quadratic == 1 && cubic == 4, "Quadratic and elliptical arc segments");
    ass_outline_free(&outline);
    puts("Modern path bounds, overlap, knockout isolation and vector clip curves passed");
    return 0;
}
