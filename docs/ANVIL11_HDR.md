# Anvil11 mono HDR prototype

## Where the game loses the highlight range

In the archived Unity and Syndicate frame traces, tone-map pixel shaders
`cebd49b1c7b69643` and `24ba79c3ea437f5b` sample an FP16 scene at t0, a
1×1 R32F exposure texture at t1 and FP16 bloom at t2. They combine those
inputs and camera constants before applying a vignette, grain, the SDR
shoulder and transfer, and film colour. Syndicate also applies local
exposure from t5 and t10. The tone-map draw writes RGBA8, then the shared
`aef3629947b07c15` ColorBalance pass applies a title LUT. The game copies
that result back to the tone-map target, composites its 2× multisampled
HUD, and makes the final copy to the game buffer. These relationships
come from the live draw order, bound resource identities, shader RDEF and
DXBC disassembly. See the render pipeline in [Lumière](LUMIERE.md) and
[Gaslight](GASLIGHT.md).

The prototype makes a separate pixel shader from each exact retail
program. It verifies the full DXBC checksum and structure, keeps the
original instructions through the vignette and returns that register as
FP16. The original tone map and colour grade must still run. This keeps
auto-exposure, bloom, local adjustment and vignette in the linear source
and leaves title grain in the original graded image. A raw copy of t0
would bypass those operations.

The isolated Wine D3D11 fixture fed the patched shaders known linear
scene, exposure and bloom inputs, exercised a nonzero vignette and
Syndicate's local adjustment, and supplied a nonzero grain factor.
The readbacks matched the expected linear values exactly in float16.
Unity produced (1.875, 2.8125, 3.75), and Syndicate produced
(3.28125, 4.6875, 6.09375). Both shaders rejected a changed DXBC body.
These values are in the game's exposed lighting scale. Absolute display
luminance requires an explicit paper-white and peak policy.

## Scene, overlays and presentation

A title adapter should pair the linear tap with the stock grade by
following the tone-map target through ColorBalance, the copy back to the
scene, the HUD composite and the final placed copy. All receipts need the
same owner, frame, extent and resource identities. An actual recorded
Bink draw invalidates scene expansion even if tone-map and depth shaders
also ran. Synthetic and recorded UI checks support decoding the final
stock SDR transfer once, preserving the LUT colour below the highlight
knee, and using only a bounded luminance gain above it. Preserve the
native HUD's blend with the unexpanded graded scene as a reference.
Syndicate's r116 HUD capture includes positive RGB in zero-alpha
texels, so unpremultiplying the HUD as an isolated layer destroys part of
the interface. Startup movies and ambiguous frames should retain the
completed stock SDR appearance at explicit paper white.

The private software Wine compose probe ran a 1024×4 neutral ramp and
a 1280×720 mixed archive control. Both used synthetic radiance through
the exact Unity tone-map prefix. The mixed control used the captured
Syndicate r116 grade and HUD and a crop of the Unity r84 movie.
The ramp measures the transform under controlled light. The fixture
GPU exposed 4× MSAA, so the resolved r116 HUD
was seeded into every sample and the shader averaged two identical
samples. The shader and CPU reference agreed within one half-float ULP.
The mixed control matched all 921,600 tap pixels exactly. Below the
knee, 452,160 pixels matched the native composite within one 8-bit code
value. In the clear-HUD region, 183,346 pixels exceeded the experimental
203-nit paper white, with a 974.35-nit mixed-frame peak and a maximum
normalized linear highlight chromaticity error of 0.000233. The neutral
ramp rose monotonically to 999.375 nits of the 1,000-nit target.
Movie and stale-grade fallback round-tripped with zero 8-bit code
difference, and the movie stayed below 203 nits. The current-frame movie
tag takes precedence over a complete world graph. The fixture also
exercises stale generation, wrong resource identity and unverified
physical output.

The transport helper checks the actual containing output
(`IDXGIOutput6::GetDesc1`). It requires attached HDR10/PQ output with
at least ten bits per channel and a finite reported peak above 80 nits.
It also requires a real FP16 flip-model buffer on the same D3D11 device,
`CheckColorSpaceSupport` with the Present bit, and a successful
`SetColorSpace1` for linear Rec.709 scRGB. In scRGB, 1.0 represents 80
nits. The helper retains no swapchain or texture references. The owner
must associate the receipt with its chain, revalidate on resize and
display changes, and acquire its current physical buffer for each copy.
The software D3D11 copy fixture preserved twenty half-float channels
byte for byte, including 1,000 nits and negative wide-gamut components.
The fixture used a synthetic receipt and did not establish HDR scanout.
[Microsoft's Advanced Color swapchain requirements](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range).

## Guarded runtime candidate

The lab-only `[hdr] mono_probe=1` carrier requires verified saved
borderless mode, an actual 1920×1080 desktop, and SR, FG and stereo
disabled. Both toggle keys must be set to `none`. The startup path
accepts the title's recorded placeholder while the game opens its
display (1280×720 in Unity r94, 1600×900 in Syndicate r128). The world
transform requires the monitor-filling 1920×1080 frame. The creation
wrappers preflight a separate two-buffer FP16 flip
carrier. The game retains its private one-buffer RGBA8 DISCARD view.
The driver and output negotiator use the physical chain. If initial
negotiation fails, the normal stock creation path runs. The software
DXGI negative control created a physical FP16 flip chain on SDR, got
`DXGI_ERROR_UNSUPPORTED` from HDR admission, then presented a stock
RGBA8 chain.

The runtime pairs tone, grade, grade return, HUD and the completed copy
by chain generation, frame and resource identity. It snapshots the
grade immediately before the actual native HUD draw because intervening
game draws may modify the earlier LUT target. A verified Bink draw
blocks the world lift in that frame. Incomplete frames use the stock
logical buffer at paper white when the FP16 carrier is still in use.
On resize or an output change the runtime revalidates the carrier.
Desktop mode, monitor or HDR loss retires it to RGBA8 while preserving
the private game target. A finite-light control kept NaN, negative
infinity and the knee at paper white and bounded positive infinity at
999.375 nits.

Unity's live r94 world trace has full-size 1920×1080 tone-map, grade and
HUD draws. Its final copy (VS `e3f30cf40f70f0a9`, PS
`286fe95ae4a8e233`, `Draw(6,0)`) uses a 640×1080 viewport at x=640
on the full-size logical RGBA8 buffer. The archived r16 SDR borderless
trace has the same final-copy rectangle. The r13 and r17 traces show the
same shaders using the full 1920×1080 viewport. The r31 disassembly
shows the vertex shader passing the texture coordinates through to the
pixel shader, which samples t0. The lab HDR carrier corrects this exact
malformed Unity viewport for the original draw when the full-size
source, logical output and scissor agree, then restores the viewport.
An isolated llvmpipe D3D11 fixture with the archived shaders and a
single-slice RTV sampled red values 0, 128, 0 at the left, middle and
right before the correction and 1, 128, 255 after it. The fixture also
checked viewport restoration and declined a narrow scissor, a normal
viewport and a missing logical-output identity.
The r94 title dump has the same middle-third coverage. The r95 paired
title and vault images verify the displayed result of the correction.

For licensed validation, use the existing disposable lab with
`display=1920x1080@60`, `display.fullscreen=on` and `display.hdr=on`.
Set `WindowMode=1`, `DisplayWidth=1920`, `DisplayHeight=1080` and
`RefreshRate=60` in the cloned game INI before launch. Restore the clone
and display settings at teardown. The Quiver `hdr --json` receipt must
show Vulkan format 97 (`R16G16B16A16_SFLOAT`), colour space 1000104002
(scRGB), and an active game and compositor HDR output. The mod status
and physical raw header separately report DXGI format 10.
The mod log records GetContainingOutput, GetDesc1, scRGB support and
SetColorSpace1 results. On each scene or movie fixture,
`quiver lab call INSTANCE hdr dump` queues one paired logical and
physical raw frame. Each file starts with three little-endian uint32
values for width, height and DXGI format, followed by packed RGBA rows.
The immutable `dump_frame`, `dump_receipt` and `dump_kind` fields
and matching log entry identify that pair. Receipt bits 0–4 are the
five world steps and bit 5 is a current-frame movie. Verify a world
witness with all five world bits and an independent HDR capture.
For a world capture only, append `world-inputs` to `hdr dump` to
request the exposed FP16 scene and the actual pre-HUD RGBA8 grade.
`hdr-exposed.bin` and `hdr-grade.bin` use the same packed format as
the paired files. Use them only when `dump_world_inputs=true` and
both file log entries match the pair's immutable frame. Movie, title
and fallback frames skip the additional readbacks.

On the original candidate, Unity r94 presented an independently
captured 1920×1080 scRGB movie at 202.97 nits peak. The movie pair
was frame 435 with receipt 32 and a maximum SDR round-trip error
of 0.093 code values. The title and vault used the paper-white
fallback. Their paired logical and physical frames and the independent
WSI image all had the same active columns, x=640 through x=1279.
The vault draw trace shows single-mip, single-layer render targets
presented as one-slice Texture2DArray views. The world guard now
admits precisely that view type, mip and slice alongside plain Texture2D.

The same original candidate on Syndicate r128 logged a 1600×900
legacy swapchain creation followed by a resize to 1920×1080 and a
first game Present at stock RGBA8. Quiver's compositor was in HDR
mode and recorded SDR transport with a full-width title and
Whitechapel scene. The original startup size guard declined the
carrier before querying HDR output. The title-specific startup size
and view changes were retested together with the viewport fix.

### Live mono validation

The signed `cc4d1fd` build ran in the existing Rayblaster labs with
GE-Proton11-12, DXVK v3.1.1-174, and the 30 fps cap. The two game logs
show successful HDR output queries and scRGB colour-space negotiation
against a 1,499-nit gamescope output. Gaslight r129 admitted its
1600×900 startup surface and revalidated at 1920×1080 before the first
game Present. Lumière r95 did the same from 1280×720 and logged its
guarded final-copy correction. Quiver independently recorded scRGB
transport for both titles. The later one-frame render traces record the
game's original draw state before the hook. Unity still supplies the
centered viewport there. The recorded logical, physical and WSI images
show the corrected result after the draw.

Gaslight r129's prerecorded movie pair at frame 553 and Bink-backed
title at frame 1310 kept the native SDR code values to within 0.094 DN.
The live title reached both outer edges in the logical and physical
images. Lumière r95's movie frame 523 and paper-white title frame 1517
also passed the paired round trip. The Unity title had 240 visible
columns in each 240-column edge band. No world inputs were read back for
any of those frames. The two labs were taken down and their cloned INIs
and baseline display, Sight and stereo settings were verified restored.

Gaslight's Whitechapel alley was recorded in world frame 2609 with all
five render receipts and matching exposed-light and pre-HUD grade
captures. The entire width was live in both paired images, with 240
visible columns in each edge band. Among 1,871,260 measured below-knee
pixels, the 90th percentile grade error was 0.057 DN. All 359 expected
expanded highlights agreed with the measured gain within tolerance.
The 95th percentile RGB error was 0.267 nits. Measured peak luminance
was 838.55 nits in the paired buffer and 811.38 nits in the adjacent
independent WSI frame.

Lumière's candlelit vault world pair at frame 2171 had all five render
receipts and matching inputs. Both paired images use the full extent
with 138 and 209 qualifying visible columns in the left and right
edge bands. Unity's native final copy sets opaque alpha for the logical
buffer. The scene grade and the raw FP16 output keep the original grade
alpha, and the physical scRGB flip ignores alpha. Requiring exact grade
RGB and the verified opaque logical alpha gives 350,694 below-knee
witnesses with a 0.025 DN grade error at the 90th percentile, and 99
expanded highlight witnesses. The latter have a
0.602-nit RGB error at the 95th percentile and match the 999.66-nit
predicted 99th percentile to within 0.29 nits. The paired and WSI frames
both reached 999.375 nits. A second camera angle in each fixture passed
the same grade, highlight and geometry checks. These results cover
mono with the measured HDR display path and SR, FG, and stereo disabled.

## Frame generation interoperability

Pharos and Aegis already share the mono `fg_color::Converter` and
`fg12_present` path. With an accepted scRGB buffer the backend packs to
RGB10A2 PQ for generation, tags the input HDR, decodes generated frames
back into FP16 scRGB, and preserves the original real frame. The
existing Anvil11 entry point admits SDR legacy swapchains, and its fitted
and paired FG paths require SDR. Mono HDR should first validate raw real
frames with SR, stereo and FG disabled. Later FG work can admit the
verified mono HDR chain, keep the SDR HUD-less source out of the HDR
evaluation, and test history across size and colour-space changes.

## Reproduce the offline checks

Run these commands from the prototype worktree. The shader and image
inputs come from the private capture workspace, so the source ships no
retail bytecode or images. The software display is separate from the
desktop and launches only the test executable.

```bash
mkdir -p build/hdr-probe
x86_64-w64-mingw32-g++ -std=c++20 -O2 -static -Isrc \
    tools/interop-test/anvil11_hdr_output_test.cpp \
    src/ports/anvil11_hdr_{output,scene}.cpp src/world/lodpatch.cpp \
    -ld3d11 -ld3dcompiler -ldxguid -o build/hdr-probe/output.exe
x86_64-w64-mingw32-g++ -std=c++20 -O2 -static -Isrc \
    tools/interop-test/anvil11_hdr_compose_test.cpp \
    src/ports/anvil11_hdr_{compose,scene}.cpp src/world/lodpatch.cpp \
    -ld3d11 -ld3dcompiler -ldxguid -o build/hdr-probe/compose.exe

capture_root=../..
cp "$capture_root"/build/anvil11-native-fg-probe/input/{cebd49b1c7b69643,24ba79c3ea437f5b}.ps.dxbc build/hdr-probe/
python3 tools/interop-test/anvil11_hdr_compose_qa.py build/hdr-probe \
    --archive "$capture_root/build/anvil11-sustained-tests/972a9ea/syndicate-live/r116" \
    --movie "$capture_root/build/anvil11-full-game-acceptance/lumiere/movie-sample.png"

export WINEPREFIX="$PWD/build/hdr-probe/prefix" LIBGL_ALWAYS_SOFTWARE=1
xvfb-run -a sh -c '
    wine build/hdr-probe/output.exe --copy &&
    wine build/hdr-probe/output.exe --display &&
    wine build/hdr-probe/output.exe --tap build/hdr-probe/cebd49b1c7b69643.ps.dxbc build/hdr-probe/24ba79c3ea437f5b.ps.dxbc &&
    wine build/hdr-probe/compose.exe build/hdr-probe/neutral.bin build/hdr-probe/cebd49b1c7b69643.ps.dxbc build/hdr-probe/neutral.fp16 &&
    wine build/hdr-probe/compose.exe build/hdr-probe/archived.bin build/hdr-probe/cebd49b1c7b69643.ps.dxbc build/hdr-probe/archived.fp16 &&
    wine build/hdr-probe/compose.exe build/hdr-probe/nonfinite.bin build/hdr-probe/cebd49b1c7b69643.ps.dxbc build/hdr-probe/nonfinite.fp16
'
python3 tools/interop-test/anvil11_hdr_compose_qa.py build/hdr-probe --verify
```

## Recording physical mono FG output

In a disposable lab, `fg-hdr-capture arm` requests one uninterrupted group. Poll
`fg-hdr-capture status` or use `fg-hdr-capture cancel`. The probe waits for
two consecutive, qualified scRGB world frames from the inline mono FG presenter.
It copies the actual swapchain buffer immediately before each driver Present and
accepts only `S_OK`. The full group contains the previous rendered image, every
generated leg in order, and the current rendered image. A resize, native-only
interruption, wrong binding or rejected Present prevents completion. The
existing SDR band and pacing trace has its own trigger and format.

After `saved`, collect the returned directory under the mod's run output.
`manifest.json` appears only after every frame and its SHA-256 have been saved.
Each indexed `.raw` holds tightly packed little-endian RGBA16F STAGING bytes from
the physical image. The sidecar gives its DXGI format and colour space, plus
equivalent Vulkan values for Quiver's raw capture reader. Each manifest entry
gives the game serial, HDR swapchain generation, HDR carrier frame and generated
index. Present sequence numbers count successful submissions during this capture.
Use a copy of the manifest to add preregistered `regions` for the grader. A
physical buffer sampled before Present demonstrates the application's submitted
pixels. Display or streaming measurements establish downstream delivery.

The recorder keeps at most seven full images, up to 224 MiB of packed pixels.
It reads one staging texture per later Present, after the measured interval.
The wait and readback each expire after 240 Present polls or 20 seconds (tested
on the next poll or status request). The current master enables FG on SDR only.
A request on that path cannot produce an HDR group. The capture adds no HDR
generation and requires the qualified mono HDR presenter to admit FG first.

A CPU-only fixture exercises the output writer with padded rows, signed scRGB,
complete 2× through 6× sequences and rejected gaps. It creates a new output
directory, with a synthetic 4× group for decoder checks.

```sh
x86_64-w64-mingw32-g++ -std=c++20 -O2 -Isrc -static \
    tools/interop-test/fg_hdr_capture_files_test.cpp -ladvapi32 -o fg-hdr-files.exe
wine fg-hdr-files.exe cpu-fg-group
```
