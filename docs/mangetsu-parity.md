# Mangetsu parity in Oborodzuki

The Round 5 port uses Oborodzuki master `1d08b5721c885703b02c52d179106f1596d54492` and Mangetsu `d1116c44d897d85ee40842b1f8b9289a29d97d87`. The reference range starts at `60e06ef0d4535c5403f446fd46b996df4d0d2560`. The [KFX](kfx-paint-extensions.md), [Round 2](mangetsu-extensions-round-2.md), [Round 3](mangetsu-extensions-round-3.md), and [parallel rendering](parallel-rendering.md) guides describe prior extensions and renderer behavior.

## Furigana

`\furim(x,y)` sets signed attachment-relative margins for subsequent furigana groups. X follows the reading axis and Y moves away from each reading's attachment side. Use a negative Y to place a reading closer to, or over, its base.

| Attachment | Positive X | Positive Y |
| --- | --- | --- |
| Horizontal above | Right | Up |
| Horizontal below | Right | Down |
| Vertical right | Down | Right |
| Vertical left | Down | Left |

Both axes use PlayRes units and the corresponding base-text scale, including `\scale`. They use `\fscx` and `\fscy` respectively for horizontal text and `\fscy` and `\fscx` for native vertical text. Reading size affects attachment geometry. Signed fractions, expressions, explicit relative operands, and animation are supported. For example, `\furim(2.5,4)\furim(~+1.5,~-2)` resolves to `(4,2)`.

An explicit margin wins over `\furipos` in either order. `\furim(0,0)` uses automatic attachment even when there is a manual position. `\furim()` restores the active style's margins and whether they were explicitly set. `\furipos()` restores the style's legacy fallback. Bare and named `\r` restore the corresponding style. A margin transform takes precedence once it starts contributing, and an animated margin reset keeps current precedence until the reset completes.

Use `OBRS` Dialogue carriers for style defaults. Existing `\furipos` values use their original coordinate convention. Horizontal neighboring readings on the same side retain clearance along the reading axis through additional base spacing, including when their perpendicular margins differ.

## Border paint

Stop gradients accept `iso` from the inner edge outward and `osi` from the outer edge inward. The directions apply to `\3grd`, `\3gra`, `\3pgrd`, `\3sgrd`, `\Nbgrd`, `\Nbga`, `\Nbpgrd`, `\Nbbgrd`, `\Nbbga` and their existing aliases. Numbered rings are independent. Positioned color still uses its script rectangle and outside fallback. RGB and inverse alpha can use separate directions. Four-corner gradients keep the four-corner syntax.

```ass
{\bord18\3grd(iso,$white,35%,&H00FF00&,$black)\3gra(osi,&H00&,&H80&)}Text
{\bs4\boxp20\bbs14\bbgrd(osi,$white,$black)}Box
```

The renderer samples separate inner and outer boundaries from transformed coverage before blur. The ring keeps its usual compositing, antialiasing and blur. Thin rings may cover only part of the ramp at screen resolution. Optional contour fields are limited to 16 megapixels per ring and fall back to solid channel paint if they cannot be built.

Use `\grdsdiso` or `\grdsdosi` to slide through a ring's thickness independently of the paint angle. A bare `\grdsd` restores the active style or actor direction. With automatic direction, a gradient destination supplies its direction, and a solid or four-corner destination uses the preceding gradient direction. A numeric direction still slides across the paint bounds. `\grds0` gives a sharp wipe. Positive widths give a soft band.

## Columns, clips, and jitter

Use `\col1` through `\col10` to select a shared column group and `\col0` to end a block. Widths reflect active dialogue at the render timestamp. Alignment, spacing, and first-cell styles remain event-local. Use matching horizontal anchors and `\colsp` settings across events that should line up. Vertical layout continues to take precedence over column layout.

`\clipsN` scales an explicit rectangular or vector clip around its geometry center. It works with `\iclip`, scaled vector drawings, `\clippos`, and animateable percentages, for example `\clip(100,80,300,240)\clips125\t(0,1000,\clips200)`. Use `\clips~+10` to add ten percentage points. `\clips0` collapses the clip. Lua clip callbacks keep their established path and do not participate in the new deferred scaling.

`\jitter0` and `\jitter()` clear jitter. Jitter accepts fractional and expression-based extents and periods. The `\img` tag aliases `\1img`.

## Parity matrix

**Implemented with documented limitations** includes features exercised by added fixtures whose Windows run still needs to pass before the status can become **Implemented and verified**. Existing coverage refers to the earlier Oborodzuki regression suites.

| Mangetsu feature | Status | Coverage or limitation |
| --- | --- | --- |
| Native furigana, normal/reverse/pairs, native vertical profiles | Implemented with documented limitations | Existing shaping and wrapping fixtures plus Round 5 CSRI margin fixture. Rendering parity uses geometry and paint comparisons across font engines. |
| `\furim`, `\furipos`, explicit zero, scale, animated precedence, `OBRS` defaults | Implemented with documented limitations | CSRI cases cover expressions, declaration order, resets, and seeks. The tests use native vertical variants and Japanese and Myanmar samples. |
| Neighboring furigana clearance and interline reservation | Implemented with documented limitations | Horizontal accommodation uses base spacing. Dedicated stepped-margin and wrapped-layout comparisons remain to be run. |
| Numeric and contour RGB/alpha gradients, native outline rings, positioned ring paint and BS4 rings | Implemented with documented limitations | CSRI tests cover independent ring ramps, direction reversal, alpha and endpoint paint. Large fields use the solid fallback. |
| Sliding stop gradients, numeric and contour direction, width expressions, fallbacks | Implemented with documented limitations | Endpoint and backward-seek fixtures cover attached, numbered, and BS4 ring paint. |
| Positioned paint, global opacity, waiting border paint, fifth-channel decoration | Implemented with documented limitations | Existing paint tests plus rendered malformed-source and inherited contour cases. Combined karaoke and positioned scrolling comparisons remain to be run. |
| Color fades, corner gradients, cycles, dots and image fills | Implemented with documented limitations | Existing KFX paint and Lua regression suites. `\img` aliases the first channel. |
| Shared `\col1`–`\col10` widths, event-local appearance and karaoke exclusion | Implemented with documented limitations | CSRI seek fixture verifies active width changes and isolation between groups. Width preflight runs on the caller before paint workers are dispatched. |
| Clip scale and translation for rectangular, vector, scaled vector and inverse geometry | Implemented with documented limitations | Focused vectors and rectangles compare rendered pixels. Lua clip callbacks continue to use the legacy clip path. |
| Timed Actor Colorcoding and style paint defaults | Implemented with documented limitations | Existing timeline test, actor positioned sources, independent style paint selection, and margin defaults. Dialogue carriers are required for hosts that drop comments. |
| Relative numbers, expressions, Unicode decimal syntax, jitter | Implemented with documented limitations | Existing numeric parser support and new jitter resets. Jitter retains Oborodzuki's established seeded displacement sequence. |
| Motion, geometry distortion, perspective and curved text | Implemented with documented limitations | Earlier extension and combined-layout fixtures. Perspective and curved text use Oborodzuki's own geometry pipeline. |
| Native scrolling and chat-related layout | Implemented with documented limitations | Existing renderer behavior. Fixed-frame positioned gradients use frame coordinates while text scrolls. |
| Actor metadata transport, Lua extensions, host APIs and font/rasterization implementation | Intentionally different | Oborodzuki uses Dialogue `OBRCC`, `OBRCCS`, `OBRS` and their aliases, supports VSFilterMod Lua callbacks, and renders through Windows host APIs. |
| Exact authored equivalence of all combined gradient, karaoke, box, scroll and perspective cases | Still missing | The cross-engine audit and rendered comparisons have not established complete equivalence. |

## Validation and performance

Windows renderer CI builds x86 and x64, tests CSRI loading, and runs the Round 5 pixel fixtures on x64. Parallel renderer validation compares the exact Oborodzuki base and candidate on one runner. The 5,400-frame KFX trial captures frame latency and memory, and the additional workload fixtures measure furigana, column, contour, and clip costs. Results include mean, median, p95, p99, worst frame, FPS, peak working set, speedup, and efficiency. Renderer hashes are compared across worker counts 1, 2, 4, 6, and 8.
