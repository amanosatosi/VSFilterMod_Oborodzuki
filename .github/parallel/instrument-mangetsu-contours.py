"""Add observers to a private build of the pinned Mangetsu reference."""
from pathlib import Path
import re
import subprocess
import sys


def instrument(root, expected):
    sha = subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()
    if sha != expected:
        raise RuntimeError(f"Expected Mangetsu {expected}, found {sha}")
    lib = root / "libass"
    source = Path("src/subtitles/RenderProfile.h").read_text(encoding="utf-8")
    stages = re.search(r"enum class RenderStage \{([^}]+)\}", source)[1]
    stages = [name.strip() for name in stages.split(",") if name.strip()]
    header = """#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <stdint.h>
enum { """ + ", ".join(f"P_{name} = {index}" for index, name in enumerate(stages)) + """ };
extern uint64_t contour_ticks[P_Count], contour_calls[P_Count];
static inline uint64_t contour_now(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}
static inline void contour_done(unsigned stage, uint64_t start)
{
    contour_ticks[stage] += contour_now() - start;
    contour_calls[stage]++;
}
static inline void contour_allocation(size_t bytes, uint64_t start)
{
    contour_done(P_ContourAllocation, start);
    contour_calls[P_ContourAllocatedBuffers]++;
    contour_calls[P_ContourAllocatedBytes] += bytes;
}
"""
    (lib / "contour_profile_ci.h").write_text(header, encoding="utf-8")
    prefix = '#include "contour_profile_ci.h"\n'

    def patch(file, changes, tail=""):
        path = lib / file
        body = path.read_text(encoding="utf-8")
        # Keep config.h and library portability definitions before Windows.h.
        last_include = list(re.finditer(r'^#include "[^"]+"$', body, re.MULTILINE))[0].end()
        body = body[:last_include] + "\n" + prefix + body[last_include:]
        for before, after in changes:
            if body.count(before) != 1:
                raise RuntimeError(f"Expected unique instrumenting anchor in {file}: {before!r}")
            body = body.replace(before, after)
        path.write_text(body + tail, encoding="utf-8")

    patch("ass_bitmap.c", [
        ("int w = bounds.x_max - bounds.x_min, h = bounds.y_max - bounds.y_min;\n    for (int y = 0; y < h; y++)",
         "int w = bounds.x_max - bounds.x_min, h = bounds.y_max - bounds.y_min;\n"
         "    uint64_t phase = contour_now();\n    contour_calls[P_ContourBoundaryMiss]++;\n    for (int y = 0; y < h; y++)"),
        ("    for (int x = 0; x < w; x++) {\n        border_edge_line", "    contour_done(P_ContourCrossings, phase);\n"
         "    for (int x = 0; x < w; x++) {\n        phase = contour_now();\n        border_edge_line"),
        ("        border_distance_line(dist + x, w, h, sites);\n    }\n    for (int y = 0; y < h; y++)",
         "        contour_done(P_ContourCrossings, phase);\n        phase = contour_now();\n        border_distance_line(dist + x, w, h, sites);\n"
         "        contour_done(P_ContourVertical, phase);\n    }\n    phase = contour_now();\n    for (int y = 0; y < h; y++)"),
        ("    // The sign records which side", "    contour_done(P_ContourHorizontal, phase);\n    phase = contour_now();\n    // The sign records which side"),
        ("    }\n}\n\nbool ass_border_depth_begin", "    }\n    contour_done(P_ContourBoundary, phase);\n}\n\nbool ass_border_depth_begin"),
        ("        scratch->inner_slot ^= 1;", "        contour_calls[P_ContourBoundaryHit]++;\n        scratch->inner_slot ^= 1;"),
        ("        void *data = realloc(scratch->data, size);\n        if (!data)\n            return false;",
         "        uint64_t alloc = contour_now();\n        void *data = realloc(scratch->data, size);\n"
         "        if (!data)\n            return false;\n        contour_allocation(size, alloc);"),
        ("    BorderDepthMap *map = malloc(sizeof(*map) + count * sizeof(*map->pixels));\n    if (!map)\n        return NULL;",
         "    uint64_t alloc = contour_now();\n    BorderDepthMap *map = malloc(sizeof(*map) + count * sizeof(*map->pixels));\n"
         "    if (!map)\n        return NULL;\n    contour_allocation(sizeof(*map) + count * sizeof(*map->pixels), alloc);"),
        ("    for (size_t i = 0; i < count; i++) {\n        bool inside_inner", "    uint64_t phase = contour_now();\n"
         "    for (size_t i = 0; i < count; i++) {\n        bool inside_inner"),
        ("    return map;\n}\n\nBorderDepthMap *ass_border_depth_map", "    contour_done(P_ContourField, phase);\n    return map;\n}\n\nBorderDepthMap *ass_border_depth_map"),
    ], """
uint64_t contour_ticks[P_Count], contour_calls[P_Count];
__declspec(dllexport) void ass_contour_profile_reset(void)
{
    memset(contour_ticks, 0, sizeof(contour_ticks));
    memset(contour_calls, 0, sizeof(contour_calls));
}
__declspec(dllexport) void ass_contour_profile_read(uint64_t *ns, uint64_t *calls)
{
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    for (unsigned i = 0; i < P_Count; i++) {
        ns[i] = (uint64_t) (contour_ticks[i] * (1e9 / frequency.QuadPart));
        calls[i] = contour_calls[i];
    }
}
""")

    patch("ass_cache.c", [
        ("    const CacheDesc *desc = cache->desc;\n    size_t key_offs", "    const CacheDesc *desc = cache->desc;\n"
         "    const bool contour = desc == &composite_cache_desc && ((CompositeHashKey *) key)->filter.border_depth;\n"
         "    uint64_t lookup = contour ? contour_now() : 0;\n    size_t key_offs"),
        ("            desc->key_move_func(NULL, key);\n\n            return", "            desc->key_move_func(NULL, key);\n"
         "            if (contour) {\n                contour_calls[P_ContourFieldHit]++;\n                contour_done(P_ContourCacheLookup, lookup);\n            }\n\n            return"),
        ("    item = malloc(key_offs + desc->key_size);", "    if (contour) {\n        contour_calls[P_ContourFieldMiss]++;\n"
         "        contour_done(P_ContourCacheLookup, lookup);\n    }\n    item = malloc(key_offs + desc->key_size);"),
    ])

    patch("ass_render.c", [
        ('    ASS_Renderer *render_priv = state->renderer;\n    ASS_ImageRGBA *img =\n        ass_rgba_image_alloc(render_priv, w, h, dst_x, dst_y, type,\n'
         '                             ASS_RGBA_OWNER_EVENT, "rendered glyph tile");',
         '    uint64_t bitmap_started = contour_now();\n    ASS_Renderer *render_priv = state->renderer;\n    ASS_ImageRGBA *img =\n'
         '        ass_rgba_image_alloc(render_priv, w, h, dst_x, dst_y, type,\n                             ASS_RGBA_OWNER_EVENT, "rendered glyph tile");'),
        ("    int rgba_stride = img->stride;\n    uint8_t *rgba = img->rgba;", "    uint64_t sampling_started = contour_now();\n    int rgba_stride = img->stride;\n    uint8_t *rgba = img->rgba;"),
        ("    return img;\n}\n\nstatic unsigned char *copy_bitmap_region",
         "    contour_done(P_RgbaSampling, sampling_started);\n    contour_done(P_RgbaBitmap, bitmap_started);\n    return img;\n}\n\nstatic unsigned char *copy_bitmap_region"),
    ])


if __name__ == "__main__":
    instrument(Path(sys.argv[1]), sys.argv[2])
