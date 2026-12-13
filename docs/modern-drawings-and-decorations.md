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

### Dedicated same-runner trials

The Windows 2022 runner exposed two physical cores and four logical processors on an AMD EPYC 9V45. The table shows the median of three trials at four workers. Speedup is each revision's one-worker mean divided by its four-worker mean. Across all reported workloads and worker counts, the harness found zero sampled pixel mismatches. Shared workloads compare the exact baseline against the candidate. New workloads compare deterministic output across candidate trials and worker counts. The full artifact includes raw samples and the 1-, 2- and 4-worker tables. [Run and results](https://github.com/amanosatosi/VSFilterMod_Oborodzuki/actions/runs/48615620314/artifacts/16444120038)

| Workload | Output | Revision | Mean ms | Median ms | P95 ms | P99 ms | FPS | Peak MiB | Speedup | Mismatches |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Round 5 contour stress | 1080p | Baseline | 61.642 | 61.216 | 86.751 | 91.346 | 16.2 | 113.4 | 2.62× | 0 |
| Round 5 contour stress | 1080p | Candidate | 61.699 | 59.229 | 87.459 | 91.287 | 16.2 | 114.7 | 2.63× | 0 |
| Legacy drawing | 1080p | Baseline | 0.261 | 0.258 | 0.283 | 0.303 | 3,834.2 | 26.2 | 1.55× | 0 |
| Legacy drawing | 1080p | Candidate | 0.247 | 0.246 | 0.277 | 0.291 | 4,044.1 | 26.1 | 1.52× | 0 |
| Legacy drawing | 4K | Baseline | 0.785 | 0.775 | 0.864 | 0.906 | 1,273.2 | 76.4 | 2.15× | 0 |
| Legacy drawing | 4K | Candidate | 0.739 | 0.729 | 0.790 | 0.836 | 1,352.9 | 76.3 | 2.09× | 0 |
| Ordinary decorations | 1080p | Baseline | 0.171 | 0.168 | 0.186 | 0.202 | 5,852.9 | 27.3 | 1.28× | 0 |
| Ordinary decorations | 1080p | Candidate | 0.167 | 0.164 | 0.176 | 0.201 | 6,001.6 | 27.4 | 1.29× | 0 |
| Ordinary decorations | 4K | Baseline | 0.458 | 0.455 | 0.494 | 0.526 | 2,181.8 | 77.9 | 1.78× | 0 |
| Ordinary decorations | 4K | Candidate | 0.452 | 0.449 | 0.491 | 0.517 | 2,213.7 | 77.9 | 1.75× | 0 |
| Modern drawing | 1080p | Candidate | 7.191 | 7.276 | 8.627 | 9.103 | 139.1 | 58.7 | 1.00× | 0 |
| Modern drawing | 4K | Candidate | 28.357 | 28.140 | 32.851 | 34.129 | 35.3 | 108.9 | 1.01× | 0 |
| Advanced decorations | 1080p | Candidate | 0.765 | 0.754 | 0.838 | 0.875 | 1,307.2 | 27.1 | 1.01× | 0 |
| Advanced decorations | 4K | Candidate | 2.223 | 2.227 | 2.417 | 2.533 | 449.8 | 75.3 | 1.00× | 0 |
| Combined 16-event stress | 1080p | Candidate | 67.330 | 67.367 | 80.713 | 87.213 | 14.9 | 144.3 | 1.96× | 0 |
| Combined 16-event stress | 4K | Candidate | 276.965 | 271.501 | 372.781 | 387.759 | 3.6 | 373.2 | 2.49× | 0 |

Absolute latencies varied across GitHub-hosted runners. The independently paired run measured Round 5 contour stress at 77.736 ms for the baseline and 76.310 ms for the candidate with four workers. Two-worker integer motion had the largest increase on the primary runner at 4.8% and increased 0.5% in the independent repeat. One-worker paint animation increased 2.8% and 1.8%. The single-event modern drawing and decoration workloads have limited event-level parallelism. The 16-event combined workload scales with worker count and remains expensive at 4K. [Independent paired results](https://github.com/amanosatosi/VSFilterMod_Oborodzuki/actions/runs/48614091449/artifacts/16442541760)

### Full 5,400-frame KFX playback

The playback comparison used the exact Round 5 baseline and renderer commit `37b76873ece67887cc698e3689b6126ab96daaa1` on an AMD EPYC 7763 runner with two physical cores and four logical processors. Timing columns average the two alternating passes at 1, 2 and 4 workers. Peak memory and worst-frame latency use the maximum of the passes. The candidate also ran one pixel-validation pass each at 6 and 8 workers. Every rendered frame matched the baseline. [Playback tables and raw frame results](https://github.com/amanosatosi/VSFilterMod_Oborodzuki/actions/runs/48614091449/artifacts/16443231596)

| Revision | Workers | Mean ms | Median ms | P95 ms | P99 ms | Worst ms | FPS | Peak MiB | Speedup | Mismatches |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Baseline | 1 | 5.087 | 4.987 | 12.305 | 15.302 | 39.483 | 196.6 | 38.9 | 1.00× | 0 |
| Candidate | 1 | 5.076 | 5.013 | 12.279 | 15.149 | 21.108 | 197.0 | 38.6 | 1.00× | 0 |
| Baseline | 2 | 3.377 | 3.287 | 7.531 | 9.293 | 13.691 | 296.1 | 45.2 | 1.51× | 0 |
| Candidate | 2 | 3.318 | 3.273 | 7.473 | 9.228 | 13.926 | 301.4 | 45.8 | 1.53× | 0 |
| Baseline | 4 | 2.914 | 2.787 | 6.381 | 8.007 | 14.600 | 343.2 | 58.8 | 1.75× | 0 |
| Candidate | 4 | 2.863 | 2.744 | 6.310 | 7.859 | 14.179 | 349.2 | 58.2 | 1.77× | 0 |
| Candidate | 6 | 3.025 | 2.905 | 6.667 | 8.375 | 16.695 | 330.6 | 67.6 | 1.68× | 0 |
| Candidate | 8 | 2.708 | 2.553 | 6.104 | 7.930 | 16.468 | 369.3 | 67.9 | 1.87× | 0 |

Windows x86 and x64 Release builds and CSRI loading passed. The x64 job also passed the focused pixel tests, existing parity suite and AddressSanitizer checks. [Windows builds and rendering checks](https://github.com/amanosatosi/VSFilterMod_Oborodzuki/actions/runs/48615620401) · [Mangetsu RGBA comparisons](https://github.com/amanosatosi/VSFilterMod_Oborodzuki/actions/runs/48615620314)

### 4K combined rendering optimization

The exact pre-change baseline was `f8beb9c24a20fd1ec7c7f92acdb25b634a3fcb80`, and the optimized renderer was `03695b4da0ba347dc2674a7e047d8da9898f5b76`. One Windows 2022 runner with an AMD EPYC 7763, two physical cores and four logical processors ran three alternating trials per revision at four workers. The original 16-event fixture used the same 120 seek timestamps in both release builds. The historical 276.965 ms result above came from the EPYC 9V45 runner. [Same-runner comparison, profiles and exact pixel checks](https://github.com/amanosatosi/VSFilterMod_Oborodzuki/actions/runs/48642953048/artifacts/16456507620)

| Workload | Revision | Mean ms | Median ms | P95 ms | P99 ms | Worst ms | FPS | CPU ms/frame | Peak MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Combined 4K | Baseline | 440.466 | 433.176 | 593.881 | 602.860 | 635.359 | 2.27 | 1,269.92 | 375.24 |
| Combined 4K | Optimized | 395.136 | 384.289 | 540.233 | 563.384 | 574.998 | 2.53 | 1,082.81 | 376.79 |
| Combined 1080p | Baseline | 107.772 | 108.063 | 128.701 | 136.463 | 137.558 | 9.28 | 333.72 | 144.77 |
| Combined 1080p | Optimized | 101.535 | 101.147 | 118.241 | 123.179 | 128.083 | 9.85 | 305.73 | 146.05 |

The same-runner 4K mean fell 10.3% with a 1.55 MiB increase in peak working set. The separate profiles show summed worker time per frame fell from 592.534 to 530.088 ms for rasterization, 534.483 to 365.168 ms for contour compositing and 319.498 to 174.187 ms for sampling paint stops. The distance-transform timings stayed near their baseline measurements. Rasterization and compositing still dominate this workload.

SSE2 now accumulates the interiors of long coverage spans in eight-pixel blocks. The original scalar endpoints and six-bit coverage arithmetic are preserved. Repeated large, unpositioned two-stop contour paints can use a bounded worker-local palette computed at all 65,536 stored depths. The original sampler still handles positioned paint, wipes and multistop gradients. All 160 comparisons matched every BGRX byte, covering 120 original 4K seeks, additional checks at 1, 2, 6 and 8 workers, and independent contour alpha with clipping. The mean of the legacy 4K drawing control moved from 1.160 to 1.155 ms. The 1080p Round 5 contour control moved from 91.156 to 88.614 ms. [Windows renderer tests](https://github.com/amanosatosi/VSFilterMod_Oborodzuki/actions/runs/48642952920)
