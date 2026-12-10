# Modern drawings and text decorations

The semantic reference is Mangetsu `3dd75989777746af40eeab793cf37df2a54a2850`. The performance baseline is Oborodzuki `c1936a92b96eaaa2e926a2cc2efd716fa2e102cd`. [Mangetsu modern drawings](https://github.com/amanosatosi/libassmod/blob/3dd75989777746af40eeab793cf37df2a54a2850/docs/modern-drawing.md) · [Mangetsu text decorations](https://github.com/amanosatosi/libassmod/blob/3dd75989777746af40eeab793cf37df2a54a2850/docs/extended-decorations.md)

## Modern drawings

`\draw1` starts a group of drawing components and `\draw0` returns to text. Positive `\p` switches to legacy drawing mode. `\p0` ends legacy mode and leaves an active modern group in effect. Keep drawing-mode switches outside `\t`. Style resets change the active style while retaining the drawing mode.

Coordinates are signed script units stored at 1/64-unit precision. An override block starts a new paint component with its own path and pen. All components in a group share a layout anchor measured from the union of their geometry after hole subtraction. Each component composites its own shadow, border rings and fill before the next component. In a mixed event the modern components paint after the conventional text and legacy drawings.

| Add | Hole | Knockout | Arguments |
| --- | --- | --- | --- |
| `m` | `hm` | `km` | `x y`, starts a contour and closes the previous one |
| `n` | `hn` | `kn` | `x y`, changes the pen without an explicit close in the same operation |
| `l` | `hl` | `kl` | End `x y` for each line |
| `b` | `hb` | `kb` | Two control points followed by the endpoint |
| `q` | `hq` | `kq` | One control point followed by the endpoint |
| `a` | `ha` | `ka` | `rx ry rotation large-arc sweep x y`, using SVG endpoint arcs |
| `s` | `hs` | `ks` | Three or more pairs of B-spline controls |
| `p` | `hp` | `kp` | Extra control pairs for an active spline |
| `c` | `hc` | `kc` | Closes the active spline |

Use a matching prefixed move before a hole or knockout segment. A hole subtracts geometry before outlining, including where holes overlap. A knockout removes the rendered contribution of its component. It cuts antialiased fill, outline, shadow and blur in one operation and can reveal previous components. Additive `q` and `a` also work in ordinary, scaled and inverse vector clips.

```ass
{\an7\pos(160,80)\draw1\bord4\3grd(iso,$white,$black)}m 0 0 l 200 0 200 100 0 100 hm 50 50 hq 100 0 150 50 100 100 50 50{\draw0}
```

The parser bounds each path to 1 MiB and 65,536 points. Boolean processing caps input and transferred contours at 8,192 points and tessellator allocations at 32 MiB. The renderer uses its own rasterizer, converting quadratic segments to cubics when supplying native outlines. It bounds knockout coverage masks to 16 megapixels. The modern path parser and libtess2 retain their copyright and redistribution notices. [Parser license](../src/subtitles/modern/LICENSE.txt) · [libtess2 license](../src/subtitles/modern/tess/LICENSE.txt)

## Underline and strikethrough bands

Enable a decoration with `\u1` or `\s1`. Advanced properties apply to horizontal base text. Native vertical text, furigana readings and curved text use their established decoration behavior. Word-level corner pins are outside the independent decoration path.

| Property | Underline | Strikeout | Arguments or default |
| --- | --- | --- | --- |
| Extension | `\ule` | `\sle` | `1` extends eligible edges to the outside bounds of the laid-out event; `0` uses the ordinary span |
| Thickness | `\ut` | `\st` | Nonnegative script units or percentage of the selected font's decoration thickness |
| Offset | `\uy` | `\sy` | Signed distance from the font-defined center, positive down |
| Padding | `\upad` | `\spad` | Signed scalar or `(left,right)`; positive values extend the band |
| Radius | `\urnd` | `\srnd` | Nonnegative script units, limited by the size of the band |
| Fill color | `\uc` | `\sc` | ASS color, inherited through the fifth channel and then text fill |
| Fill alpha | `\ua` | `\sa` | ASS inverse alpha, inherited independently of fill color |
| Fill gradient | `\ugrd` | `\sgrd` | `angle,color[,offset%,color…],color` |
| Border thickness | `\ubord` | `\sbord` | Nonnegative script units, with explicit zero removing the outline stack |
| Border color | `\ubc` | `\sbc` | ASS color for the first outline |
| Border alpha | `\uba` | `\sba` | ASS inverse alpha for the first outline |
| Shadow | `\ushad` | `\sshad` | Signed diagonal shadow depth; defaults to the text offsets |
| Blur | `\ublur` | `\sblur` | Nonnegative Gaussian radius; defaults to text blur |
| Separation | `\usep` | `\ssep` | `1` separates the decoration even with default band geometry; `0` clears the flag |
| Rendering plane | `\ulayer` | `\slayer` | `0` default, `1` behind text, `2` in front |

Continuous bands use selected shaping metrics and share an outline across internal color or alpha changes. Multiline extension uses laid-out edges after wrapping, alignment and columns. Padding applies to the continuous band's ends. The default planes are behind text for underlines and in front for strikeouts.

Use numeric expressions or explicit relative operands such as `\ut((100+50)%)` and `\uy~-2`. `\t` animates numeric geometry, effects and paint. The layer and separation flags are discrete. Bare property tags restore the active style defaults. Write canonical tags in an `OBRS` Dialogue carrier. The ASS Style field selects the style, and bare or named `\r` reloads the appropriate properties.

```ass
Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,OBRS,{\ule1\ut200%\upad(5,15)\urnd2\uc&HFFFFFF&\ubord0}
Dialogue: 0,0:00:01.00,0:00:05.00,Default,,0,0,0,,{\u1}Name\NDepartment
```

## Validation and measurements

The standalone geometry regression passed as a 32-bit and 64-bit Windows executable. The x64 CSRI suite passed using the workflow-built DLL, including overlapping component order, backward seeks, concurrent instances and exact output at 1, 2, 4, 6 and 8 workers. Representative interior vector pixels and multiline extension also matched the semantic checks through Mangetsu's direct RGBA API. The Windows workflow builds the native renderer and runs the sanitizer checks.

The parallel workflow runs the exact pre-change and candidate DLLs on the same runner. Its 5,400-frame KFX comparison and ordinary drawing, decoration and existing contour controls check for pixel mismatches. The dedicated benchmark records mean, median, P95, P99, FPS, peak working set, and worker scaling for three alternating trials. It runs dedicated drawing, decoration and combined workloads at 1080p and 4K. Workloads using the new syntax have candidate measurements because the baseline cannot render them. [Windows renderer workflow](https://github.com/amanosatosi/VSFilterMod_Oborodzuki/actions/workflows/c-cpp.yml) · [Parallel renderer workflow](https://github.com/amanosatosi/VSFilterMod_Oborodzuki/actions/workflows/parallel-renderer.yml)
