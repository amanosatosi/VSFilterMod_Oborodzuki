"""Render representative contour features through CSRI and Mangetsu RGBA."""
import ctypes as c
from contextlib import ExitStack
from pathlib import Path
import runpy
import struct
import sys
import zlib


helper = runpy.run_path(".github/parallel/gradient-slide-direction.py")
W, H, CSRI, DRAW, RECT, script, rgb = (helper[key] for key in ("W", "H", "CSRI", "DRAW", "RECT", "script", "rgb"))
RED, BLUE = "&H0000FF&", "&HFF0000&"


def rgba_frames(path, source, times):
    dll = c.CDLL(str(path.resolve()))

    def ass(name, result, *args):
        method = getattr(dll, "ass_" + name)
        method.restype, method.argtypes = result, args
        return method

    ptr, integer = c.c_void_p, c.c_int
    with ExitStack() as cleanup:
        library = ass("library_init", ptr)()
        assert library, "Mangetsu library initialization failed"
        cleanup.callback(ass("library_done", None, ptr), library)
        renderer = ass("renderer_init", ptr, ptr)(library)
        assert renderer, "Mangetsu renderer initialization failed"
        cleanup.callback(ass("renderer_done", None, ptr), renderer)
        for method in ("set_frame_size", "set_storage_size"):
            ass(method, None, ptr, integer, integer)(renderer, W, H)
        ass("set_fonts", None, ptr, c.c_char_p, c.c_char_p, integer, c.c_char_p, integer)(
            renderer, None, b"Arial", 4, None, 1)
        mutable = c.create_string_buffer(source)
        track = ass("read_memory", ptr, ptr, ptr, c.c_size_t, c.c_char_p)(library, mutable, len(source), None)
        assert track, "Mangetsu rejected the semantic fixture"
        cleanup.callback(ass("free_track", None, ptr), track)
        render = ass("render_frame_rgba", ptr, ptr, ptr, c.c_longlong, ptr)
        blend = ass("composite_images_bgra", integer, ptr, ptr, integer, integer, integer)
        free = ass("free_images_rgba", None, ptr)
        results = []
        for time in times:
            pixels = c.create_string_buffer(W * H * 4)
            images = render(renderer, track, time, None)
            assert images, f"Mangetsu did not produce RGBA tiles at {time} ms"
            try:
                assert blend(images, pixels, W, H, W * 4) == 0
            finally:
                free(images)
            results.append(pixels.raw)
        return results


def png(path, frame):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    rows = bytearray()
    for y in range(H):
        row = frame[y * W * 4:(y + 1) * W * 4]
        pixels = bytearray(W * 3)
        pixels[0::3], pixels[1::3], pixels[2::3] = row[2::4], row[1::4], row[0::4]
        rows += b"\0" + pixels
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def verify(name, render, root):
    base = DRAW + r"\1c&H00FF00&\bord18"
    contour = lambda direction: rf"\3grd({direction},{RED},{BLUE})"
    iso = render(script(base + contour("iso")), [500])[0]
    osi = render(script(base + contour("osi")), [500])[0]
    # Anchor samples to each engine's actual vector fill edge.
    y = 150
    left = next(x for x in range(W) if rgb(iso, x, y) == (0, 255, 0))
    dominance = lambda frame, x: rgb(frame, x, y)[0] - rgb(frame, x, y)[2]
    assert dominance(iso, left - 4) > dominance(iso, left - 14), name
    assert dominance(osi, left - 4) < dominance(osi, left - 14), name
    alpha = render(script(base + r"\3c&HFFFFFF&\3gra(iso,&H00&,&HFF&)"), [500])[0]
    assert rgb(alpha, left - 4, y)[0] > rgb(alpha, left - 14, y)[0], name

    # Ring 2 runs from black to white independently of ring 1's red/blue ramp.
    rings = render(script(base + contour("iso") + r"\2bs14\2bgrd(iso,$black,$white)"), [500])[0]
    first = rgb(rings, left - 4, y)
    second = rgb(rings, left - 28, y)
    assert first[0] > first[1] and second[0] > 100 and max(second) - min(second) < 4, name

    stencil = base + r"\3c&H00FFFF&" + rf"\3pgrd(0,0,640,150,iso,{RED},{BLUE})"
    positioned = render(script(stencil), [500])[0]
    assert rgb(positioned, left - 12, 125)[2] > 10 and rgb(positioned, left - 12, 175)[1] > 200, name

    start = base + rf"\3grd(0,{RED},{RED})"
    end = rf"\3grd(iso,{BLUE},{BLUE})"
    for width in (0, 8):
        animated = script(start + rf"\grds{width}\grdsdosi\t(0,1000,{end})")
        begin, middle, finish, seek = render(animated, [0, 500, 1000, 500])
        assert begin == render(script(start), [0])[0] and finish == render(script(base + end), [1000])[0], (name, width)
        assert begin != middle != finish and seek == middle, (name, width)

    animation = render(script(DRAW + r"\1c&H00FF00&\bord6" + contour("iso") + r"\t(0,1000,\bord18)"), [0, 1000, 0])
    assert animation[0] == animation[-1] and rgb(animation[0], left - 12, y) == (0, 0, 0), name
    assert rgb(animation[1], left - 12, y) != (0, 0, 0), name

    box = r"\an5\pos(320,180)\fs58\bord0\shad0\bs4\boxp12\bbs18"
    box_iso = render(script(box + rf"\bbgrd(iso,{RED},{BLUE})", "Contour O8"), [500])[0]
    box_osi = render(script(box + rf"\bbgrd(osi,{RED},{BLUE})", "Contour O8"), [500])[0]
    assert box_iso != box_osi, (name, "BS4")
    for tag, frame in (("iso", iso), ("osi", osi), ("alpha", alpha), ("rings", rings), ("positioned", positioned),
                       ("soft-wipe", middle), ("thickness", animation[1]), ("bs4", box_iso)):
        png(root / f"{name}-{tag}.png", frame)
    print(f"{name}: contour directions, alpha, numbered rings, positioned paint, wipes, thickness, BS4, seeks passed", flush=True)


if __name__ == "__main__":
    directory, output = map(Path, sys.argv[1:3])
    output.mkdir(exist_ok=True, parents=True)
    for label in ("baseline", "candidate", "mangetsu"):
        dll = directory / f"comparison-{label}" / "renderer.dll"
        render = (lambda data, times: rgba_frames(dll, data, times)) if label == "mangetsu" else CSRI(dll).frames
        verify(label, render, output)
