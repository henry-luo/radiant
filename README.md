# Radiant

Radiant is the native layout, rendering and UI engine. Under D9.1.1v4 it depends on lambda-input; Lambda supplies optional scripting adapters.

`radiant/` owns the native sources and `build_targets.json` is the manifest imported by Lambda. Input headers and archives resolve through `INPUT_ROOT` (default `../lambda-input`); Radiant does not link whole `lib` or `lambda` source directories. Radiant owns platform event capture, hit testing, layout, rendering and the state store; Lambda supplies event handling and scripting through native host interfaces (D9.1.1v4, D9.1.3v2).

Run `./setup-mac-deps.sh`, `./setup-linux-deps.sh`, or
`./setup-windows-deps.sh` to prepare input and install Radiant's graphics
packages (D9.1.1v4, D9.1.3v2). Set `LAMBDA_INPUT_ROOT` or `INPUT_ROOT` to
select the input checkout. Add `--dry-run` to inspect the steps; Linux and
Windows setup still need native platform verification.

`make PROFILE=debug` or `make PROFILE=release` builds `libradiant.a` against the matching input profile. `make radiant.exe` builds the standalone layout/render executable. It links Lambda's existing runtime and scripting adapters as the executable host, while the Radiant archive remains independent of the runtime. The executable supports `layout`, `render`, and `render-batch`; use `./radiant.exe layout --help` or `./radiant.exe render --help` for options.

`make run-radiant-baseline` runs the owner-local native GTest suites and the layout baseline, even if one group fails. `make test-native` runs only native GTest suites. `make test-layout-smoke` loads every static fixture without a scripting host and checks for a produced view tree. The shared layout and media fixtures use the sibling `lambda-test` checkout. Device-specific cases may require local hardware and are reported as skipped when unavailable.

`make lint ARGS='--rule ^no-int-cast-radiant$'` runs the owner-local layout
integer-cast rule using `ast-grep` (`brew install ast-grep`). Integer exceptions
require a same-line `// INT_CAST_OK: <reason>` comment. `make test-lint` checks
the gate's rejection and suppression behavior. The rule belongs to Radiant
under D9.1.1v4 / D9.1.3v2 and needs no Lambda runtime or Python clang module.

`make test-layout-baseline` builds `radiant.exe` by default, runs the native smoke pass, and compares the existing `baseline` and `baseline-js` suites against browser geometry using `test/layout/test_radiant_layout.js`. The executable's script host uses the configured runtime and adapter archives in `LAMBDA_ROOT` (default `../Lambda`), which also supplies package/WPT resources; it does not invoke `lambda.exe`. Select a different executable in the runner with `--exe <path>` (also `--radiant-exe`), or set `RADIANT_EXE` for the make target. The native archive and smoke target remain independent of Lambda runtime (D9.1.1v4, D9.1.3v2). Existing mismatches fail the target. No scored baseline or reference is weakened to make it pass.

For example, `./radiant.exe layout page.html --view-output temp/page.json` writes a view tree, and `./radiant.exe render page.html -o temp/page.png` renders an image. To run a selected fixture with a specific host, use `node test/layout/test_radiant_layout.js --exe ./radiant.exe --host-cwd ../Lambda -c baseline -t baseline_801_display_block.html`.

Use `LAYOUT_BASELINE_SUITES=baseline` for static geometry alone, `LAYOUT_BASELINE_CONCURRENCY=3` to change the shared process limit, and `ARGS=--json` for the existing runner's JSON summary. The default geometry tolerance remains 5 CSS pixels, matching the RI-004 checks. The comparison report is saved to `temp/layout-baseline/results.log`; host scratch/cache/log files stay under that directory, and corpus-runner scratch stays under `temp/`.

On macOS, `make test-native-closure` force-loads the complete Radiant and input archives without Lambda runtime or DOM libraries. Its client initializes native UI, lays out HTML, and hit-tests HTML and SVG. It checks native linkage separately from the unit tests.

`make test-navigation-cli LAMBDA_HOST=../Lambda/lambda.exe` checks startup fragment navigation and timer retention. Its layout cases use `radiant.exe`; its view cases use the selected Lambda host because the standalone executable does not provide `view`. The native build and baseline do not require the external executable. Replay inputs, results and logs stay under `temp/navigation-cli/`.

`make test-scene3d-index-sharing LAMBDA_ROOT=..` uses the optional Lambda host to
check Scene3D index-buffer sharing, source edits, pixels and context recovery.
The host remains outside the Radiant archive under D9.5.6v2.
`make test-scene3d-shader-cache LAMBDA_ROOT=..` checks more than 32 shader
programs, shared-material variants, reprojection, failure rollback and context recovery.
`make test-scene3d-shader-skin LAMBDA_ROOT=..` checks custom shader skinning,
animated shadows, high palette rows and invalid profiles (D5.5.1–D5.5.2).
`make test-scene3d-animation-bindings LAMBDA_ROOT=..` checks 1,400 animated
properties through rendering, clip edits and playback commands (D5.5.1–D5.5.2).
`make test-scene3d-physics-audio LAMBDA_ROOT=..` checks that audio parameter
edits retain the physics source and that pending authored body edits still
reach the physics world under D10.1.7.
`make test-scene3d-transmission-alpha LAMBDA_ROOT=..` checks alpha coverage,
transmission, and single-pass blending through the native scene host (D9.5.6v2).
`make test-scene3d-runtime-resume LAMBDA_ROOT=..` checks native-window resume
after a blocked input handler against the document clock (D10.1.7).


## Scene3D audio

The native mixer has 256 shared voice records. A scene can register 4,096
clips, 256 sources, 64 buses including master and 4,096 live cue records.
Submit at most 32 commands per batch. One armed source reserves one voice.
Offline jobs retain their separate limits of 32 sources and 64 events.

A Scene3D document has room for 8,704 readers and stream reservations under
a 512 MiB default PCM budget. Ordinary documents start with 128 readers and
96 voices per submix. Each immutable sample buffer is charged once across
readers. The native host may call `radiant_audio_pcm_budget(doc, bytes)`
before loading a bank. It cannot lower the limit below current usage.

### Native PCM producer

Use the document owner thread and the APIs in [audio.hpp](radiant/audio.hpp).
The existing Lambda clip interface continues to take encoded bytes.
The following calls are for native hosts under D5.5.2 and D9.5.6v2.

1. Open a stream with `radiant_audio_stream_open`. Choose a ring of 1 to 96,000
   frames. The ring counts against the document budget.
2. Call `radiant_audio_stream_write` with interleaved finite stereo float
   samples at 48 kHz and a stream-relative frame offset starting at zero.
   A packet holds up to 65,536 frames. Advance by the returned frame count
   and retry any suffix after the consumer frees space. Gaps insert silence
   and overlap skips already submitted frames.
3. Call `radiant_audio_stream_start` with an absolute document frame or zero
   for the next buffer, a gain from zero to one and an optional bus route.
   Audible starts require document activation under D11.3.1. A future start
   reserves a voice and consumes no samples before its deadline.
4. Poll `radiant_audio_stream_snapshot` for queued frames and underruns.
   Starvation holds the stream cursor. Route or device loss sets an error.
   Call `radiant_audio_stream_finish` to drain, then `radiant_audio_stream_close`
   to free the ring. Closing early stops playback.

Run `make test-scene3d-audio-capacity LAMBDA_ROOT=..` with a rebuilt Lambda
host for a headless test of all four scene limits together. It also checks
overflow, retained readers and cancellation. For native mixing, routing,
cue timing and streaming, build `make PROFILE=debug build/test/test_audio_player_gtest`
and run `LAMBDA_AUDIO_OUTPUT=offline build/test/test_audio_player_gtest`.

## CSS Shapes

Horizontal floats support `shape-outside` basic shapes and rounded reference
boxes, `shape-margin` and alpha contours from local/data raster images using
`shape-image-threshold`. Retained style changes rebuild the contours. Float
placement, `clear` and independent block avoidance retain margin-box geometry.
Remote CORS admission, vertical/fragmented contours, gradient images and broader
shape grammar remain extensions. See the [implementation and qualification
record](../vibe/impl/Radiant_Impl_CSS_Shapes.md) for the admitted scope and limits.

The self-contained [visual test page](test/html/css_shapes_visual.html) compares
rectangular wrapping, circles, ellipses, polygons, rounded insets, shape margins
and two image-alpha thresholds. Render it with:

```sh
./radiant.exe render test/html/css_shapes_visual.html -o temp/css-shapes/visual.png --viewport-width 1120 --viewport-height 1500
```

## Paged fragmentation qualification

`make build/test/test_paged_fragmentation_gtest` builds owner-local paging
regressions; run `./build/test/test_paged_fragmentation_gtest`. Paged
fragmentation uses the shared layout, anchor reservations and bounded
reference replay. It supports forward and end-relative `float-defer`
(`last` and negative offsets) for page references in one-column, one-sequence
flows. End-relative destinations before the committed anchor install earlier-page
reservations through bounded reference replay.
Explicit `column-fill:balance` balances the final equal-column native body page,
including its column floats and notes.
Horizontal flex/grid formatting rows use common line fits, row spans, explicit
breaks and row avoidance. Oversized/nested items fit their ordinary content at
legal line/block boundaries; concurrent peers stay independent. Single-column
flex works in either resolved direction. Wrapped physical-Y flex lines continue
independently, and vertical flex/grid capture the track family on the physical
pagination axis. Horizontal rows remeasure destination tracks through the normal
formatter; uncommitted flex/grid items can repack when wrapping or auto-placement
changes. Split ordinary item content replays line widths and publishes boxes at
their actual continuation tracks. Vertical principal flows fit ordinary blocks
and committed line allocations along X in either direction, preserving glyph
orientation, widows, forced breaks and continuous editions. Page indexes and
resource ownership
follow D9.1.1v4 / D9.1.3v2 and D5.5.1 / D5.1.4. See
[vibe/impl/Radiant_Impl_P7_Fragmentation.md](../vibe/impl/Radiant_Impl_P7_Fragmentation.md).

The collector saves immutable source/host hashes, decoded preview pixels,
physical PDF geometry and independent Poppler rasters. The manifest supplies
separately authored placement controls and literal color witnesses. It requires
libpng, pdfinfo and pdftoppm; use a fresh output directory.

```bash
LAMBDA_HOME=../Lambda-opus/lmd python3 scripts/qualify_paged.py --exe ./radiant.exe --output temp/paged-qualification-run
make PROFILE=release -j8 build/test/paged_composition_bench
LAMBDA_HOME=../Lambda-opus/lmd python3 scripts/qualify_paged.py --exe ./radiant.exe --composition-exe ./build/test/paged_composition_bench --output temp/paged-qualification-optimized
```

The optimized client times composition of fixed 21-page and 300-page workloads,
excluding loading, export and retirement, and checks geometry/glyph digests across
samples. Debug clients refuse timing. The report records current source counts,
release build flags and the explicit user waiver of the lost historical archive;
old speedup and source-reduction values are not reclassified as passing.
Without `--exe` or `--composition-exe`, the collector only inventories sources.
Named-page width changes support open ordinary-flow chains with auto or fixed
absolute widths; fixed ancestors retain their measure while auto ancestors resume
the new page width. Percentage-containing and independent formatting contexts
remain outside that ordinary-flow continuation profile. Unequal columns, nested
formatters or anonymous topology inside width remeasurement, topology changes
inside active split items, richer definite-size/alignment combinations, vertical
auxiliary/multicolumn producers, changing vertical inline capacity, multi-sequence
scheduling and platform qualification remain separate extensions. RI-032 retains
the earlier measured composition slowdown.
