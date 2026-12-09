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
The r94 title dump has the same middle-third coverage, but there is no
matching title draw trace. Confirm the title and a prerecorded movie
with the correction enabled in the next live test.

For the first licensed validation, use the existing disposable lab with
`display=1920x1080@60`, `display.fullscreen=on` and `display.hdr=on`.
Set `WindowMode=1`, `DisplayWidth=1920`, `DisplayHeight=1080` and
`RefreshRate=60` in the cloned game INI before launch. Restore the clone
and display settings at teardown. The Quiver `hdr --json` receipt must
attest game format 10/scRGB and an active HDR compositor output.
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
and view changes still require a new world and transport check.

## HDR and Super Resolution layout probe

The lab-only `[hdr] sr_layout_probe=1` startup flag also requires
`mono_probe=1` and its original admission checks. SR, FG and stereo
remain off. Unity's 1280×720 and Syndicate's 1600×900 startup buffers
retain their original sizes. At the first matching resize with the
verified monitor-filling 1920×1080 client, the carrier keeps a physical
1920×1080 output and gives the game one private 1280×720 RGBA8 buffer.
The game sees the same logical extent through the DXGI descriptor,
buffer and client-coordinate hooks. The carrier associates that extent
and texture with a generation. It publishes them after successful
allocation and DXGI resize. A matching repeat can reuse the exact same
driver surface, while an unrelated resize returns to native sizing.

The ordinary D3D11 SR route observes those extents without creating a
second virtual framebuffer or evaluating DLSS. The probe presents the
whole logical image through a spatial paper-white blit while scRGB is
active, or through a spatial RGBA8 blit after HDR retirement. The
existing equal-extent HDR world compose uses its original shader.
The opt-in `hdr` status includes the render extent, output extent and
generation and identifies the path as spatial only. A licensed follow-up
must verify that the game actually draws its scene at the logical size,
then qualify the HDR evaluation and the full-output HUD separately.

Unity r96 reached the exact split but its game settings still reported
1920×1080. In the vault trace the depth, tone-map, grade and HUD stages
all ran at 1920×1080. The final copy used a 426×720 viewport at x=426
on the logical 1280×720 buffer. The spatial output reproduced that
buffer at 1920×1080 with 0.040 SDR-code p99 error, so the transport
alone did not establish the render mode.
Gaslight r130 kept full-width title and gameplay with the same split.
Its world spatial comparison reached 0.173 SDR-code p99 error, but the
engine continued to draw the scene, depth, grade and HUD at 1920×1080.
In both ports only the final private game buffer had become smaller.

The layout follow-up uses the existing window-thread Settings::Apply
path after a committed scRGB split survives startup. It re-enumerates
render modes at two thirds, requests 1280×720 and retains 1920×1080 as
the physical output. An accepted mode request is a settings receipt.
Only the subsequent scene and depth trace verifies the applied render
extent. On Unity, the centered-third fix can also handle the witnessed
720p logical viewport, with both the shader source and destination
required to match the supported logical size.

A software D3D11/DXGI fixture exercised both startup sizes on
llvmpipe. An outstanding physical-buffer reference made the first
resize fail and kept the original descriptor, client extent and logical
texture. After releasing the reference, both fixtures committed
1280×720 over 1920×1080, reused the verified physical carrier on a
logical-size echo, and discarded the previous logical texture and
frame receipt. An unrelated resize left the split mode. The fixture
read the expected left and right colors on the first and last rows of
both the FP16 image and the RGBA8 fallback. The native 1920×1080 control
reported the same edge values with the probe off.

### One-lane HDR evaluation probe

The additional startup flag `[hdr] sr_eval_probe=1` enables the
experimental evaluator on the same lab chain. Leave ordinary SR, FG
and stereo disabled and set the game's antialiasing to Off. The layout
must reach 1280×720 internally. A 1280×720 logical back buffer alone
does not establish that. In the Unity r96 vault and Syndicate r130
layout-only traces, both games still rendered the depth, scene and HUD
stages at 1920×1080 after the carrier adopted the smaller logical
texture. Unity's final copy used the middle third of its logical image.
Syndicate's final copy filled the whole 1280×720 logical image.

The evaluator qualifies the complete same-frame scene chain, the
1280×720 R32F native depth draw and its exact full VS/PS camera binding,
and a separately witnessed output-size 2× MSAA HUD. It reconstructs
camera motion from consecutive unjittered poses, as the existing SR
code does. An ambiguous deferred list, an unmatched camera, or a
missing HUD or scene receipt leaves the game's complete image on the
paper-white fallback. The HUD mirror leaves the game's original draws
and clears in place.

The HDR prefilter combines the exposed FP16 scene and the native
pre-HUD grade at render size. NGX evaluates that FP16 image once with
`IsHDR`, render-resolution motion and reverse depth on the verified
NVIDIA D3D11 device. The prefilter already includes game exposure, so
the evaluator supplies a 1×1 unit exposure and a pre-exposure of 1.
This probe uses zero jitter and resets after a generation change,
an evaluation gap or a camera teleport. The gain guide and mirrored
HUD are applied at output size before scaling to scRGB. The first
licensed evaluation still needs captured scene and motion verification.

The `hdr` status distinguishes successful HDR SR frames from the spatial
fallback and records the current rejection reason. A successful world
inputs dump adds the normalized render input, output gain guide, NGX
output and resolved native HUD to the same logical and physical frame
receipt. The dump reports the associated SR frame, generation and
history reset. The shaders passed independently with software D3D11.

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

## HDR Super Resolution colour stages

The isolated SR shader bundle prepares the same bounded highlight gain
as the mono HDR prototype before reconstruction. `prefilter` takes the
verified exposed FP16 tap at t0 and the raw UNORM pre-HUD graded color
at t1. Both inputs and the private FP16 target have the render extent.
The target's linear Rec.709 RGB uses paper white = 1. A single scalar
gain applies to all three channels. At and below the knee the stage
passes the decoded grade unchanged within FP16 precision. Nonpositive
light and NaN keep gain at 1. Positive infinity is bounded at the
configured peak ratio. The bounded shoulder also remains finite with a
narrow valid knee width.

`prepareGainGuide` reads that same grade at t1 and the exact prefiltered
FP16 SR input at t2. It computes an RGB ratio between their spatial
footprints at output size. The prefilter gain stays scalar per render
pixel. The output ratio needs three channels because spatial filtering
can mix differently colored texels with different gains. Guide channels
are bounded to `[1, peak / paper white]` and near-zero references use 1.
The software control uses output pixel centers and zero render-pixel
offset. A live jitter-to-sample-origin conversion still needs proof.

`composeOutput` takes the finite normalized HDR SR result at t3, the
output-sized FP16 guide at t4, and the matching output-sized raw UNORM
2× MSAA HUD at t5. Transparent zero-RGB HUD texels return the exact
input radiance. Other texels recover the stock SDR reference from the
gain ratio and use the verified native blend in code space to derive
light transmission and additive emission. Fully opaque white writes 1,
even over a brighter scene. The shader preserves the input SR alpha.
The eventual caller applies final game-copy placement and converts the
completed eye to scRGB at presentation.

All stages use full, origin-zero private views with one mip and one
slice. The caller checks device, generation, simulated frame, eye, source
identity, extents, native HUD view and blend, sample origin, color
encoding and successful reconstruction before combining the resources.
`SrShaderParams` validates finite parameters, extent limits and
representable FP16 range. Stage inputs other than the exposed source
must be valid for their declared formats and the SR and guide results
must be finite. Movie or incomplete graphs fall back through the
existing completed SDR path. The shader bundle has no runtime caller
yet and makes no carrier, NGX or game changes.

An isolated Wine D3D11 fixture compiled all three `ps_5_0` stages and
ran them on llvmpipe at 1280×720 to 1920×1080. Its reconstruction oracle
was a separately drawn linear sampler. The test composited synthetic and
archived HUD data, with distinct values for samples 0 and 1 in 160,159
pixels of the fixture's 4× allocation. The shader reads only those two
samples. Independently calculated CPU results matched each measured
prefilter, guide and composition channel within one FP16 ULP. All
1,906,101 transparent HUD pixels, including a signed HDR swatch, and
all 7,325 opaque white pixels were exact. The maximum compose difference
against the two-lane reference was 0.793 nit at 203-nit paper white. A
deliberately shifted guide increased it to 10.110 nits. This measures
shader math and resource bindings through D3D11. Actual HDR DLSS
reconstruction and a game-owned 2× HUD still require live validation.

## Full-width FP16 stereo transport fixture

The offline stereo transport uses the existing two region copies at 1:1 into an
FP16 `2W×H` driver buffer. `StereoPair` expects two independently composed `W×H`
scRGB eye textures from the same immediate device, chain, generation, HDR frame
and render serial. Each world eye must have a complete native HDR graph receipt.
An explicit flat paper-white path can instead copy one completed source into
both panes, preserving the source’s authored framing. It records a separate
flat result. The fixture covers full-width packing of real frames.

Optional diagnostic capture stages both source eyes and the packed buffer before
the actual Present. The receipt and complete raw triplet become available after
that exact full-image, non-test Present returns `S_OK`. A missed Present, partial
update, changed generation, or reused render serial discards the capture. Only
private staging textures survive through submission. The offline fixture
gets a real flip-chain buffer from Wine D3D11. Its HDR negotiation receipt is
synthetic. The fixture checks raw FP16 including values above 1.0, negative
channels, signed zero and alpha. After staging it overwrites the original left
texture and verifies the saved eye still contains the submitted pixels. A flat
control preserves its authored borders, and a deliberate right-first control
preserves the optical source labels.

### Native eye observer

`[hdr] native_eyes_probe=1` with the existing lab-only mono HDR switch allows
`stereo hdr-native SEPARATION_MM` on the canonical 1920×1080 borderless mono
carrier. The guarded track requires native AA off, equal render and output
size, and SR and FG off. The actual display still receives one mono frame.
The native replay keeps its internal scope. The HDR observer inside it admits
only the exact owner immediate context with a matching recorder serial and HDR
generation/frame. It reuses the verified DXBC tap, grade-return, 2× MSAA HUD
and final-copy graph, including the signed Unity viewport correction. The
recorder and stereo's before/after draw callbacks still forward the recorded
commands and manage the camera and render state.

The probe composes the private left FP16 eye before replay changes the shared
game and HUD targets. Replay starts with fresh HDR graph identities and its
own exposure and grade textures. After completing or rejecting the right eye,
the probe restores the original left logical RGBA8 and graph. Ordinary mono
presentation uses the completed left image while the shared HUD holds replay
contents. The completed output is discarded on a change of owner or frame.
A witnessed Bink frame can produce a single private paper-white image and
keeps its authored framing without right-eye replay.

The world receipt reports the HDR generation, frame and recorder serial. The
six `hdr-private-*` files cover the separate FP16 output, FP16 exposed light,
and RGBA8 pre-HUD grade for each eye. The movie receipt covers just the left
paper-white image. These are private render readbacks before actual Present.
The full-width path wraps the two immutable eye outputs and complete native
graph receipts as `StereoEyeImage` entries for `StereoPair`. HDR SR additionally
needs per-eye jitter, submitted depth and the
camera after stereo substitution, along with separate NGX history and HUD
readiness. [Stereo replay](../src/ports/anvil11_stereo.cpp) ·
[HDR tap](../src/ports/anvil11_hdr_runtime.cpp) ·
[FP16 transport](../src/ports/anvil11_hdr_stereo.cpp)

The software fixture verifies private graph ownership, fresh right-eye state,
off-serial rejection, restoration of the left graph and reset at a new epoch.
Optional archived camera blocks exercise the actual reprojection for each
title, preserve zero separation bit for bit, and check eye-center distance and
the sign of near-object disparity. At 64 mm requested separation the archived
Unity and Syndicate blocks measured 64.003 and 64.034 mm respectively. The
one-metre foreground projection moved +56.067 and +28.087 pixels at their
respective archived render sizes. These checks use recorded camera constants
and synthetic eye textures. Live replay and external HDR stereo remain
acceptance work.

```bash
mkdir -p build/stereo-proof
x86_64-w64-mingw32-g++ -std=c++20 -O2 -static -Isrc \
    tools/interop-test/anvil11_hdr_stereo_test.cpp \
    src/ports/anvil11_hdr_{stereo,compose,output}.cpp \
    src/ports/gaslight_stereo_camera.cpp \
    -ld3d11 -ldxguid -o build/stereo-proof/anvil11_hdr_stereo_test.exe
(
    cd build/stereo-proof
    export WINEPREFIX="$PWD/prefix" WINEDLLOVERRIDES='d3d11,dxgi=b'
    export LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe VK_DRIVER_FILES=/dev/null
    xvfb-run -a wine ./anvil11_hdr_stereo_test.exe
)
```

### Native scRGB carrier

The native desktop prototype runs within a lab with `[hdr] mono_probe=1` and
`native_wide_probe=1`, `[stereo] mode=auto` or `sbs` and `output=sbs`, and the
native resolution and AA settings from the private-eye control. SR and FG are
off. Admission requires the existing HypXR Wine-Wayland oversized-buffer
capability, a matched native HDR stereo window and a real 1920×1080 raw client.
The initial FP16 carrier remains 1920×1080 until the owned window and stereo
output qualify. Promotion and demotion change the actual DXGI buffer width and
reset the HDR and replay epochs while keeping the private game buffer at
1920×1080. HDR requires the observed display descriptor and successful scRGB
selection at each size. An uncertified world frame fills the width with a mono
image and skips the pair receipt. A witnessed Bink movie copies its paper-white
image and authored bars into both panes. [Resize and admission](../src/ports/anvil11_hdr_runtime.cpp)

The `hdr` status reports `native_sbs` with actual carrier and eye dimensions,
epoch, successful world/movie counts and the most recent saved Present.
`hdr dump stereo` queues one qualified capture. Read `hdr-native-sbs-E-P.json`
after `dump_present` advances and the committed filename matches epoch E and
Present P. Its three raw files carry tightly packed little-endian RGBA FP16 in
optical left, optical right and actual carrier order. The sidecar records DXGI
format, DXGI color space, pair order, frame and recorder serial. Match those to
an independently captured full-width `quiver lab hdr --json` and raw WSI
receipt. Attach each local raw image's SHA-256 and shape and label the three
images with the single Present tuple when preparing the acceptance scorer's
manifest. The scanout witness must independently show Vulkan format 97 and
`EXTENDED_SRGB_LINEAR_EXT`. World fixtures need a distinctive close highlight
with signed disparity, registered HUD paper-white controls and a zero-separation
control. Movie fixtures compare both panes and authored bars against the matching
SDR film frame. [Readback transaction](../src/ports/anvil11_hdr_stereo.cpp)

The software fixture above also performs actual DXGI FP16 resizes
1920×1080 → 3840×1080 → 1920×1080 and successful Presents using WineD3D and
llvmpipe. The wide world and film each preserve 66,355,200 bytes across both
eyes and the packed back buffer, including signed zero and an 800-nit world
sample. A stale mono negotiation cannot authorize a wide copy. The display
negotiation input is synthetic. Live HDR signaling and optical replay still
require the external acceptance capture.

Rayblaster's SDR r93 Lumière capture measured 1920×1080 per eye in the actual
3840×1080 Quiver carrier, and Gaslight r127 measured 1280×720 per eye in
2560×720. Independent eye and packed captures reported zero packing error.
Mono HDR runs have separately verified Vulkan format 97 and linear scRGB at
1920×1080 with `display.hdr=on`. The new headless admission requires the trusted
Quiver SBS hint, the exact 3840×1080 monitor geometry and an actual scRGB flip
surface of that size. A successful pair requires a raw client filling the same
monitor and a 1920×1080 private game eye. The native desktop admission still
requires a 1920×1080 raw client and the HypXR capability check. [Lumière r93](LUMIERE.md) · [Gaslight r127](GASLIGHT.md)

### Rayblaster headless HDR SBS fixture

After the shared licence and GPU slots clear, use the existing `lumiere` lab
with the `lab-prologue-vault` save. Save the stopped lab's display and environment
fields and the exact cloned `ACU.ini` bytes. Use the same isolated overlay and
real clock as r93, adding the HDR display setting from r95. The known startup
placeholder is 1280×720 for Unity and 1600×900 for Syndicate, from the prior
mono HDR swapchain traces. Either placeholder stays the game's logical size
until its native resize. The physical buffer stays at 3840×1080, and only a
native logical frame with the complete per-eye replay can issue a world receipt.
The software guards exercise both placeholders, a mismatched title, a stale
placeholder and three wrong output sizes. [Extent checks](../tools/interop-test/anvil11_hdr_stereo_test.cpp)

Use these lab settings and the overlay's `[hdr] mono_probe=1`,
`native_wide_probe=1`, `headless_wide_probe=1` with `[stereo] mode=sbs` and
`output=sbs`. Keep native antialiasing, SR and FG off, the mod's resolution and
refresh set to `game`, and the live DLSS toggle bindings set to `none`.

```bash
quiver --source agent:pharos-codex --machine rayblaster lab edit lumiere \
    display=3840x1080@60 display.fullscreen=on display.hdr=on env.QUIVER_DISPLAY_STEREO=sbs
quiver --source agent:pharos-codex --machine rayblaster lab set lumiere \
    acini:Graphics.WindowMode=1 acini:Graphics.DisplayWidth=1920 \
    acini:Graphics.DisplayHeight=1080 acini:Graphics.RefreshRate=60 \
    acini:Graphics.AntiAliasingMode=0
```

Confirm the exact overlay and stream hint from the run receipt. At the stable
vault anchor, `hdr` should report `transport=quiver`, `active=true`, physical
3840×1080, eye 1920×1080, and a growing `world_submitted` count. Request separate
`hdr dump stereo` captures on Bink and in-world. An unwitnessed flat or a
transient replay miss duplicates the game image for the stream without a
qualified pair receipt. Independently require Quiver's app and Gamescope HDR
status and the actual full-width `shot --hdr` raw WSI image for each control.
The raw sidecar from `shot --hdr` has a capture request number. Compare the
actual pixels to associate it with a renderer Present and record a standalone
WSI witness if the raw images came from different frames. At teardown take down
only this run and restore the saved display geometry, fullscreen and HDR flags,
entire environment and exact cloned INI. Confirm they match the saved baseline
before releasing the lab. Syndicate can repeat the same geometry in the existing
`gaslight` lab using `seq4-evie` and its cloned `AC.ini`.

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
