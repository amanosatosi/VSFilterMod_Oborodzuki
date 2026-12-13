"""Equivalent ASS inputs for the contour cache benchmark and seek tests."""
from pathlib import Path


def extra_fixtures(root):
    header = Path(".github/ci/shared.ass").read_text(encoding="utf-8").split("Dialogue:", 1)[0]
    contour = (r"\bord5\2bs8\3grd(iso,$white,50%,&H10A0F0&,$black)"
               r"\2bgrd(osi,$black,$white)\2bga(iso,&H50&,&H00&)")
    shapes = {
        "paint": contour + r"\t(0,4000,\3grd(osi,$black,$white)\2bga(osi,&H00&,&H60&))",
        "wipes": contour + r"\grds0\3gras7\grdsdosi\3gra(90,&H00&,&H20&)"
                          r"\t(0,4000,\3gra(iso,&H20&,&H80&)\2bgrd(180,$white,$black))",
        "blur": contour + r"\t(0,4000,\blur8\1bblur3\2bblur5)",
        "integer-move": contour,
        "subpixel-move": contour,
        "outer-thickness": contour + r"\t(0,4000,\2bsx18\2bsy5)",
        "inner-thickness": contour + r"\t(0,4000,\xbord12\ybord3)",
        "ten-rings": contour + "".join(rf"\{i}bs2\{i}bgrd({'iso' if i % 2 else 'osi'},$white,$black)"
                                       for i in range(3, 11)) + r"\t(0,4000,\10bs6)",
        "mixed-contour": (r"\bord1\2bs14\3grd(0,$white,$black)\2bgrd(iso,$white,$black)\3bs2"
                          r"\4bs8\4bpgrd(0,0,1920,1080,osi,$black,$white)\1grd(45,$white,$black)"
                          r"\t(0,4000,\frz14\2bsx18\2bsy2)\clip(80,40,1660,890)"),
        "box-rings": (r"\bord0\bs4\boxp8\boxr5\1bbs3\2bbs6\bbgrd(iso,$white,$black)"
                      r"\2bbgrd(osi,$black,$white)\2bbga(iso,&H00&,&H40&)\t(0,4000,\2bbs10\frz15)"),
    }
    paths = {}
    for name, tags in shapes.items():
        events = []
        for index in range(16):
            x, y = 250 + index % 4 * 400, 120 + index // 4 * 220
            position = rf"\pos({x},{y})"
            if name in ("integer-move", "subpixel-move"):
                shift = index * 2 + 30
                if name == "integer-move":
                    position = rf"\move({x},{y},{x + 80},{y - 80},0,4000)"
                else:
                    position = rf"\move({x},{y},{x + shift},{y + 40},0,4000)"
            body = f"Contour O8 {index}"
            if name == "mixed-contour" and index % 2:
                position += r"\p1"
                body = "m 0 0 l 140 0 140 72 0 72 m 22 18 l 22 56 118 56 118 18"
            events.append(f"Dialogue: {index},0:00:01.00,0:00:05.00,Default,,0,0,0,,"
                          rf"{{\an5{position}\shad0{tags}}}{body}" + "\n")
        output = root / f"{name}.ass"
        output.write_text(header + "".join(events), encoding="utf-8")
        paths[name] = output
    return paths
