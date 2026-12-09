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

The archived Anvil11 game chains are one-buffer RGBA8 DISCARD chains.
The next integration step is a lab-only ordinary-mono borderless
carrier, initially with SR, FG and stereo off. The relevant entry points
are `hk_CreateSwapChain`, `hk_GetBuffer`, `hk_GetDesc`,
`hk_ResizeBuffers` and `present_frame` in `anvil11.cpp`. Before
advertising any change to the game, check the actual game HWND and the
adapter output for that monitor. Preflight an FP16 flip chain or keep
the stock creation path if allocation or colour negotiation fails.
Retain one private RGBA8 game buffer at the engine's size and describe
it as RGBA8 to game callers. The driver and present path must see the
physical buffer. Revalidate the carrier when the window changes monitor
or resizes. If the HDR output is lost, keep the game target and return
to SDR presentation. Keep the per-frame receipt on the presenting
chain and require a completed native copy before publishing a world or
movie image. The standalone fixtures exercise the offline transport
and shaders.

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
    wine build/hdr-probe/output.exe --tap build/hdr-probe/cebd49b1c7b69643.ps.dxbc build/hdr-probe/24ba79c3ea437f5b.ps.dxbc &&
    wine build/hdr-probe/compose.exe build/hdr-probe/neutral.bin build/hdr-probe/cebd49b1c7b69643.ps.dxbc build/hdr-probe/neutral.fp16 &&
    wine build/hdr-probe/compose.exe build/hdr-probe/archived.bin build/hdr-probe/cebd49b1c7b69643.ps.dxbc build/hdr-probe/archived.fp16
'
python3 tools/interop-test/anvil11_hdr_compose_qa.py build/hdr-probe --verify
```
