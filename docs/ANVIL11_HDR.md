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
stock SDR transfer once, keeping the graded image as the base and
applying a bounded highlight gain to it (see "The highlight curve"
below). Preserve the
native HUD's blend with the unexpanded graded scene as a reference.
Syndicate's r116 HUD capture includes positive RGB in zero-alpha
texels, so unpremultiplying the HUD as an isolated layer destroys part of
the interface. Startup movies and ambiguous frames should retain the
completed stock SDR appearance at explicit paper white.

The compose probe results in the next paragraph, and every live nit
figure in this document, were measured with the luminance-knee curve
used up to Gaslight dev.12 and Lumière dev.10. "The highlight curve"
gives the current fixture results.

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

### The highlight curve

`highlightGain` in `src/ports/anvil11_hdr_curve.h` is the only copy. The
mono, native-eye, Unity alias, HDR SR and HDR FG paths all use it
(static: `kComposeShader` and `kSrSceneShaders` both include that text,
and the FG composite works on the finished SR scene).

**What was wrong.** Up to Gaslight dev.12 and Lumière dev.10 the world
was the finished SDR grade times one luminance gain with a knee at
exposed luminance L = 4, half way to peak at L = 16. Below the knee the
game's own shoulder stayed in force, so the two stops from L = 1 to 4
added about 75 nits. Above it the output more than doubled from L = 8 to
16. In log-log terms the slope fell to 0.14 and then rose to 1.2 (the
table below). The colour came from the grade, which the shoulder had
already bleached: at L 3.5-4 the median saturation (1 - min/max, linear)
was 0.40 in the light and 0.15 in the grade (measured, Syndicate
`hdr-live-gaslight-r2/world`). A true HDR screenshot of a cloudy
Syndicate sky on a 1000-nit monitor shows both effects (measured on the
final output only): 90% of the frame is below 199 nits and 95% below
253, the clouds have a median saturation of 0.01-0.04, and the sun is a
near-1000-nit patch with a steep edge.

**The game's shoulder.** Both retail tone maps end in the same
per-channel operator, `x / (0.9771 x + 1.4656)`, clamped to 1, which it
reaches at x = 64. A 1/2.2 power and the film LUTs follow (static: the
Syndicate disassembly, and the same constants in Unity's DXBC). The
exposed-light tap is x.

**The curve.** With `r = peak / paper white`, each channel of the
decoded grade is multiplied by

```
L = luminance of the exposed light
x = L * (channel / L) ^ (L^2 / (L^2 + 4))
gain = 1 + (r - 1) * x / (x + 2.5 r) * x^2 / (x^2 + 1)
```

- The grade is still the base, so the LUT's tint, contrast and shadows
  carry over. The last factor keeps the gain near 1 where the game barely
  compresses: +0.3% at L = 0.2 and +3% at 0.5.
- `x / (x + 2.5 r)` has no knee and approaches peak asymptotically. Fully
  undoing the shoulder is 1.5 in place of 2.5 (derived: B/A of the
  shoulder). See "Why 2.5".
- In the mid-tones x is the luminance, so the game's saturation is kept.
  In the highlights x moves to each channel's own light (half way at
  L = 2), which gives back what the per-channel shoulder removed. No
  colour is added that the exposed light does not have: neutral light
  gets the same gain on all three channels.
- Each gain is within [1, r]. No channel can exceed peak, and with
  peak = paper white the result is the stock SDR image. NaN and negative
  light count as zero and infinite light as 65504.

Neutral light at paper 203 and peak 1000, in nits, with the local log-log
slope in brackets (the curves are exact; the SDR response is a smoothed
fit of the medians of eight Syndicate captures, measured up to L = 17.7
and interpolated to the shoulder's white at 64;
`anvil11_hdr_curve_qa.py table`):

| L | SDR grade | Old | New |
|---|---|---|---|
| 0.01 | 1.1 | 1.1 (0.94) | 1.1 (0.94) |
| 0.05 | 4.5 | 4.5 (0.99) | 4.5 (0.99) |
| 0.2 | 21 | 21 (1.18) | 21 (1.19) |
| 0.5 | 60 | 60 (1.03) | 62 (1.11) |
| 1 | 110 | 110 (0.68) | 126 (0.93) |
| 2 | 156 | 156 (0.36) | 225 (0.74) |
| 4 | 184 | 184 (0.14) | 350 (0.55) |
| 5.5 | 191 | 202 (0.50) | 415 (0.49) |
| 8 | 195 | 273 (1.07) | 494 (0.43) |
| 11 | 198 | 395 (1.20) | 561 (0.39) |
| 16 | 200 | 594 (0.90) | 642 (0.32) |
| 32 | 202 | 871 (0.28) | 773 (0.22) |
| 64 | 203 | 968 (0.07) | 871 (0.13) |

Above L = 0.5 the new slope only falls; the old one rebounds by 1.07.

Medians on saved captures (measured inputs; both curves computed offline):

| Capture, L | SDR | Old | New | Saturation: light / SDR and old / new |
|---|---|---|---|---|
| Syndicate r2, 0.18-0.25 | 23 | 23 | 23 | 0.38 / 0.35 / 0.35 |
| Syndicate r2, 0.9-1.1 | 109 | 109 | 125 | 0.52 / 0.52 / 0.53 |
| Syndicate r2, 2.5-3 | 172 | 172 | 278 | 0.42 / 0.22 / 0.33 |
| Syndicate r2, 3.5-4 | 183 | 183 | 338 | 0.40 / 0.15 / 0.28 |
| Syndicate r2, 5-6 | 191 | 201 | 411 | 0.28 / 0.06 / 0.17 |
| Unity r120, 0.18-0.25 | 26 | 26 | 26 | 0.82 / 0.82 / 0.82 |
| Unity r120, 0.9-1.1 | 87 | 87 | 100 | 0.93 / 0.76 / 0.79 |
| Unity r120, 3.5-4 | 158 | 158 | 287 | 0.92 / 0.34 / 0.68 |
| Unity r120, 8-10 | 178 | 268 | 456 | 0.77 / 0.06 / 0.41 |

**Why 2.5 (large bright areas).** A cloud deck fills much of the frame at
L of about 1.5-8, so its level was chosen explicitly. The old curve was
inverted on the screenshot above and replaced (approximate: it assumes
neutral light and the Syndicate response, and it moves HUD pixels too):

| Constant | Frame mean | 90% / 95% / 99% | Above 400 / 600 nits |
|---|---|---|---|
| old curve | 74 | 199 / 253 / 459 | 1.3% / 0.7% |
| 1.5 (undo the shoulder) | 132 | 491 / 572 / 686 | 16% / 3.1% |
| **2.5** | 113 | 407 / 478 / 589 | 10.5% / 0.9% |
| 4 | 99 | 343 / 401 / 500 | 5.1% / 0.5% |

With 1.5 the bright clouds reach 60% of peak, which leaves the sun less
than twice as bright. With 2.5 they sit near 400-480 nits, with the sun
at about twice that. 4 is the softer alternative. This is a judgement,
not a measurement of preference.

**Synthetic sky test.** The captures have under 0.6% of pixels above
L = 4, so the captured Syndicate light was scaled up 2-4 stops and
regraded through a fit of the measured light-to-grade response (1.35 code
values RMS on the captures; 3.9 for Unity). At +3 stops, 34% of the frame
is above L = 4: the 50/90/99% levels go from 163/284/540 nits to
246/499/617, no pixel is above 80% of peak, and the median saturation at
L 4-16 goes from 0.09 to 0.30 (light 0.50). This is synthetic; it isn't a
capture of a real sky.

**Noise.** Title grain is added to the light before the shoulder (static)
and stays in the grade. On smooth areas Syndicate's grade residual is
0.34 code values, about 8-bit rounding, and Unity's is 0.72 (measured).
The gain comes from the smooth FP16 light, so the relative noise is
unchanged within 0.01 percentage points in every range checked (computed
on the captures).

**Fixtures (software Wine D3D11, current curve).** The compose probe
matches its CPU reference within one half-float ULP. With peak = paper
white the world path matches the native composite within one 8-bit code
value (one also in shadows below L = 0.1 at peak 1000). Stale-grade and
movie fallbacks still round-trip with zero code difference. NaN and
negative infinity give 202.97 nits and positive infinity 999.375.
`compose.exe --paths` runs one captured world through the mono, Unity
alias, HDR SR (identity in place of NGX) and HDR FG shaders: mono matches
the CPU within 0.1%, SR and FG within 0.17%, and opaque white HUD is
202.97 nits in all four. Luminance is monotone in exposure for 6,000 hues
at seven peak/paper ratios from 1 to 125 (computed); the weakest channel
of a strongly coloured light can fall very slightly as it does.

**Strength.** `[hdr] highlights = soft | standard | strong` (restart) sets
the constant: 4, 2.5 or 1.5. The shaders compile with it at startup.

**In Syndicate (live, framework lab, headless HDR10 2560x1440, peak 1000).**
In r25 (DLSS Quality, 1707x960, standard) a real cloudy sky was captured
with its light and grade. Light at L 2.5-3 gives 276 nits and at 3.5-4 gives
339, against 172 and 184 with the old curve on the same capture; the frame's
maximum was 393 nits, and DLSS had no failures. In r27 (upscaling off, soft)
the physical buffer matched the CPU reference with a median error of 0.03%
above 200 nits, and HUD white was 202.97 nits.

**In Unity (live, rayblaster lab, peak 1000).** In r134–r135 the output matched
the CPU reference with a median error of 0.2–0.9%. In r139 sky seen through
windows measured 841 nits median (434–907 for 5–95%) with a treetop still
distinct in it. Runs and sizes: [LUMIERE.md](LUMIERE.md#hdr-on-a-desktop-monitor).

**Not verified here.** Unity on a real monitor, a stream, and a scene with
the sun in view (the brightest light in the captured sky is L = 5).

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

### HDR on a desktop monitor

`[hdr] desktop=1` (Sight: **HDR on this monitor**, Display page) gives
Lumière and Gaslight native HDR on a local HDR monitor of any size and
refresh. It is the same carrier as the Quiver streams (a private RGBA8
game buffer, a 2-buffer FP16 scRGB flip swapchain, the exact tone-map
tap, five-pass frame receipts) with a desktop geometry guard instead of
the stream's. Code: `desktop_configured`, `desktop_mono`, `plan_desktop`
and `native_eval` in `src/ports/anvil11_hdr_runtime.cpp`,
`desktop_extent` in `src/ports/anvil11_hdr_layout.h`, and
`hdr_mode_sizes`, `wanted_scale` and the DLAA arming in
`src/ports/anvil11_sr.cpp`. Default off; with it off nothing changes
(static: every new path is behind `desktop_configured()`).

**What runs in HDR (live, framework lab r18–r24, below).**

- **Any monitor size.** The game's buffer must be the monitor's size once
  startup is over, in Borderless (`Game window mode at startup`). Before
  then any bootstrap surface up to the monitor's size is carried
  (Syndicate's 1600×900, Unity's 1280×720 or the saved mode).
- **DLSS at any quality or custom scale.** After 120 frames, with the
  game filling the monitor, the target is planned from the configured
  render scale with the same scale floor and mode-list shapes as SDR
  DLSS (`sr::hdr_mode_sizes`: `client_of`, `shown_of`, `safe_scale`).
  Once NGX is ready the game is asked for that mode through its own
  settings path (the stream's signed Quality request), and NGX
  reconstructs the linear FP16 scene (IsHDR, unit exposure) to the
  monitor's size. The quality is read at startup: a change applies at the
  next start.
- **DLAA** (`quality=dlaa` or scale 1, or a floor that lifts the scale
  to 1): no mode change; NGX evaluates the native scene at the monitor's
  size once NGX is up and the game's antialiasing is off.
- **Upscaling off:** native HDR, the game's own antialiasing.
- The game's antialiasing is switched off for DLSS and DLAA through
  `[upscaler] game_aa_off`, as for SDR DLSS (live, r18: `antialiasing 1 -> 0 (renderer)`).
- **Paper white and peak.** `[hdr] paper_white` (default 203, 80–500)
  sets the game's white; `[hdr] hud_white` (default 0 = the same, else
  80–500; "HDR HUD brightness") sets the HUD's during play, while full-screen
  menus and movies follow paper white; `[hdr] peak` (default 0 = the
  monitor's reported peak, at most 1000; else 80–10000) bounds the
  highlights. All are read at startup and only for the desktop route:
  Quiver streams keep the fixed 203-nit policy.
- **Vert+ and Unity's culling** are untouched by the carrier: they run
  on the camera and culling uploads. HDR DLSS now records the camera
  after Vert+ (it used to drop any camera with a Vert+ zoom), so its
  motion matches a Vert+ scene on a display narrower than 16:9 (live in Unity
  at 2560×1600, r141–r143).

**Borderless at the first launch.** The carrier is chosen when the game
creates its swapchain, from the window mode in the game's own settings
object. `[graphics] window_mode=1` is applied only from frame 120, so
turning it on together with `desktop=1` in a game saved as Fullscreen
gives SDR on that launch (`verified-borderless=0`); the game saves
Borderless and the next launch is HDR (reported from a real session). The
log now says that one more restart is needed. **Game window mode at
startup** = Borderless avoids it: Quiver writes `WindowMode` to the game's
ini before launch (static; this combination was not run). The mod doesn't
write the mode into the settings object before the swapchain: nothing
shows that the renderer hasn't already read Fullscreen by then, and a game
that then goes exclusive on the flip carrier is untested.

**Reflex stuck at 10 fps.** NVIDIA's driver sleep can hold every frame for
about 100 ms: 10 fps on an idle GPU. HDR is not the cause, as these notes
said before. Quiver's Sight layer starts it (live, framework, Syndicate,
NVIDIA 620.85.02, 22 December):

- The layer adds one queue submit before a present when it has something to
  draw or copy, and tags it with the frame's ID
  (`VkLatencySubmissionPresentIdNV`). DXVK tags its own submits the same way.
- One exact capture (`quiver lab shot --hdr`) is one such frame. With the
  tag, the hold began within seconds in 5 of 5 runs, HDR (r49, r54, r59,
  r60) and SDR (r50). With a copy of the layer that leaves the tag out,
  2 of 2 runs stayed normal (r53, r55). Ordinary screenshots never start it
  (r51 and earlier).
- Showing and hiding the HUD or opening and closing the panel costs single
  sleeps of about 100 ms with the tag (r62, r64; once about half a second)
  and none without it (r61, r63). A HUD that stays on is fine: a real
  session of 24 minutes had no hold.
- Turning the sleep mode off and on again does not clear it (r59, r60).

Quiver's layer leaves the tag out since commit 811cdbde. With it installed
(live, rayblaster RTX 5090, 22 December), three exact captures per launch
changed nothing: Syndicate r168 at 5120×1440 stayed at 155-157 fps with 0.12 ms
of sleep, Unity r157 at 2560×1440 at 120 fps with 0.06-0.08 ms. Not tested: a
remote play capture, which tags its own submit.

Whether the driver or the layer's use of the tag is at fault is not known:
no test without the layer was made. `hold_check` (`src/reflex/reflex.cpp`,
all ports) stays as the safety net: when the sleep takes over 60% of the
time below 15 fps for two seconds, the sleep mode goes off for 1.5 s, and if
the frame rate at least doubles it stays off for the session (Unity r135: 10
to 57 fps; r137: 10 to 226 fps; Syndicate r29: 10 to 192 fps). The frame cap
still holds.

**62 fps in the background.** Syndicate runs at 60-63 fps while another
window has the focus. In a real session on a desktop (24 minutes, 5120×1440
DLAA) the median was 133 fps with the game focused and 62 with the browser
focused, and the changes follow the focus within seconds. Reflex slept about
0.1 ms per frame and no cap was set. Not known: whether the game or the
window system slows it down.

**SDR-only.** Stereo 3D, FSR upscaling and FSR frame generation. With any of
them on at startup the carrier is not created and the game runs the ordinary
SDR path, with the reason logged (`hdr: HDR output requested; using SDR
because …`; live for FSR frame generation, static for the other two). Turning
stereo on later retires HDR to SDR for the session. DLSS Frame Generation runs
in HDR since Gaslight dev.17 and Lumière dev.14 ("Frame generation on a desktop
HDR monitor" below); it needs DLSS or DLAA on, and with upscaling off at
startup the game stays in SDR, with that reason logged (live). `[display] resolution` and `refresh` are ignored while HDR owns
the layout (logged); the monitor's mode is used. The DLSS hotkey does
nothing in HDR. HDR DLSS jitters the camera as SDR does since
Gaslight dev.15 and Lumière dev.12 ("Camera jitter in HDR" below).

**Fallback.** If DXGI reports no HDR output on the game's monitor, the
log lists each output's colour space, bit depth and peak and says what to
set, for example (framework r24, SDR gamescope):

```
hdr: output 0 (the game's monitor): colour space 0 (12 = HDR10/PQ), 10 bits, peak 1499.0 nits, attached=1
hdr: HDR requested but the output isn't HDR (PROTON_ENABLE_HDR=unset DXVK_HDR=unset PROTON_ENABLE_WAYLAND=unset ENABLE_GAMESCOPE_WSI=unset): launch with PROTON_ENABLE_HDR=1 (DXVK's HDR colour spaces) and PROTON_ENABLE_WAYLAND=1 under a compositor with HDR on for this monitor; using SDR
```

The game then runs SDR with the configured upscaler (r24: the SDR DLSS
Quality request at frame 120, 980 DLSS evaluations, 0 failures). A
window that leaves the monitor-filling size, a partial Present or an
output that leaves HDR retires the carrier to RGBA8 SDR for the session
(`hdr: desktop HDR retired …`), as for the streams. Nothing presents
black: before a world frame is matched the game's own image is shown at
paper white.

**Linux (Proton, Wayland).** The mod only sees DXGI. DXVK reports an HDR
output (`DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020` in `GetDesc1`) only
with `DXVK_HDR=1` (GE-Proton sets it from `PROTON_ENABLE_HDR=1`) and a
Vulkan surface that offers HDR10 PQ. With `PROTON_ENABLE_WAYLAND=1` the
game uses Wine's Wayland driver, whose Vulkan surface gets HDR colour
spaces only when the compositor implements `wp_color_management_v1` and
the monitor is in HDR mode (Hyprland: the monitor rule's `cm, hdr` with
`bitdepth, 10`, or its automatic HDR switching for fullscreen HDR
clients where the installed version has it). So a desktop launch needs:
the monitor in HDR in the compositor, `PROTON_ENABLE_WAYLAND=1`,
`PROTON_ENABLE_HDR=1` (or `DXVK_HDR=1`), `[hdr] desktop=1`, and
Borderless at the monitor's resolution. A nested gamescope with
`--hdr-enabled` (`ENABLE_GAMESCOPE_WSI=1`, `DXVK_HDR=1`) is the other
route; that is what the lab uses. These requirements are static (from
DXVK's and Proton's documented switches); the real Hyprland route was
not run (see "Not verified").

**Lab results (framework RTX 5070 Laptop, `gaslight` instance, Syndicate,
`seq4-evie` in Whitechapel, headless gamescope HDR10 PQ with
`display.fullscreen=on`, Borderless, real clock).** Nits are from
`quiver lab shot --hdr` raw scRGB captures (BT.709 luminance, 1.0 =
80 nits); HUD white is the median of neutral pixels near the brightest in
the HUD's "LB" prompt, ammo count and minimap.

| Run | Display | Mode | Render | Mod status | DLSS ok / fail | World max | HUD white |
|---|---|---|---|---|---|---|---|
| r18 | 2560×1440 | DLSS Quality | 1707×960 → 2560×1440 | `dlss`, 4,919 HDR SR frames | 4,823 / 0 | 897 nits | 202.97 nits |
| r19 | 2560×1440 | DLAA | 2560×1440 → 2560×1440 | `dlaa`, 3,624 HDR SR frames | 3,857 / 0 | 981 nits | 202.97 nits |
| r20 | 2560×1440 | upscaling off | 2560×1440 | `native`, 4,940 world frames | — | 965 nits | 202.97 nits |
| r21 | 2560×1440 | DLSS Performance, paper 250, peak 600 | 1280×720 → 2560×1440 | `dlss`, 3,152 HDR SR frames | 3,047 / 0 | 347 nits (≤ 600) | 250.00 nits |
| r22 | 5120×1440 | DLSS Quality | 3413×960 → 5120×1440 | `dlss`, 3,054 HDR SR frames | 3,174 / 0 | 505 nits | 202.97 nits |
| r23 | 1920×1080 | Quiver stream route (regression: `mono_probe`, `stream_geometry_probe`, `stream_sr`) | 1280×720 → 1920×1080 | 3,567 HDR SR frames, `spatial_native` HUD | 4,135 / 0 | 885 nits | — |
| r24 | 2560×1440 SDR | DLSS Quality, `desktop=1` | 1707×960 → 2560×1440 (SDR) | carrier not created, log above | 980 / 0 (SDR) | SDR | — |

Every HDR run logged the same sequence (r18): `negotiated scRGB 1600x900
FP16 flip carrier … (desktop)`, `desktop resize 2560x1440 -> 2560x1440`,
`desktop DLSS plan 1707x960 -> 2560x1440`, `requesting 1707x960 game mode`,
`accepted the native backbuffer echo for the signed 1707x960 Quality mode
request`, `layout render=1707x960 output=2560x1440`, `first SR scene
rendered 1707x960 -> 2560x1440 in FP16`. The world frames before the save
loaded, menus and the loading screen presented at paper white (`present
SDR paper-white`) and the world in HDR (`present scene with SR`).
`quiver lab hdr` reported the FP16 scRGB swapchain and gamescope's HDR
output in each HDR run. At 32:9 the game kept its HUD in the 16:9 centre
and showed more to the sides (r22 capture). The highlights above paper
white in r18 were 1,876 pixels (212 above 400 nits), on the hidden blade
and lit stone. These highlight figures predate the current highlight
curve.

**Not verified.**

- Lumière (Unity) on any desktop shape: Unity is not installed on
  framework. Static: the Unity-specific parts are generalised (the final
  copy and Bink fit use the planned target instead of the fixed
  1280×720 → 1920×1080 pair; Unity's reshaped mode row, for example
  1708×1067 shown for 1707×1067 at 2560×1600 Quality, is accepted as the
  same split and passed to the signed echo; SR off and DLAA ask Unity for
  the monitor's native mode as the phone stream does, so its scene targets
  match the buffer). `scripts/package-port unity -` builds and the options
  lint.
- Unity on a real monitor. The person has played Syndicate in HDR on their
  own desktop monitor and reported faults there ("Camera jitter in HDR"
  and "62 fps in the background"); that was play, not a measurement.
- `PROTON_ENABLE_WAYLAND=1` under Hyprland in the lab, refresh
  above 60 Hz (the request carries `EnumDisplaySettings`' rate; the lab
  is 60 Hz), and NVIDIA's Wayland HDR surface. The 5070 Laptop's 8 GB
  ran 5120×1440; the RTX 5090 was not used.
- Stereo with `desktop=1` (static: the startup refusal and the retire rules
  above).

### Quiver mono HDR streams

`[hdr] stream=1` opts Lumière or Gaslight into native mono HDR on
the next launch. The default is off. Quiver's `Target::Display`
launch contract supplies its gamescope display and stream capture
socket. The host adds `ENABLE_GAMESCOPE_WSI=1` and
`PROTON_ENABLE_HDR=1` only after negotiating HDR. The mod requires
those settings, a matching DXGI HDR output and successful FP16 scRGB
negotiation. The normal SDR path still handles SDR streams, desktop
launches and profiles with DLSS, frame generation or stereo enabled.

In a dedicated Quiver profile with its own game settings, enable
**HDR in Quiver streams** and set **Game window mode at startup** to
Borderless. The startup option patches the title's saved
`Graphics/WindowMode` before it creates the swapchain. Set resolution
and refresh to the game's settings, and turn off DLSS, frame generation,
both toggle keys and stereo. For the tested rendering setup, turn off
game antialiasing and use the default Extend view in Unity.

The stream presenter keeps the native game texture and transport at the
same size once the game fills the monitor. The landscape geometry guard
accepts even widths and heights, heights from 720 to 2160, widths up to
3840, and aspect ratios from 16:9 to 9:4. This includes an iPhone's
2346×1080 and 2868×1320 modes. The specific bootstrap size for either title
and the saved 1920×1080 mode may precede a resize. Unity's existing
mode-list translation may normalize a requested alias only when it
resolves to the actual monitor extent. The game's completed image is
presented at 203-nit paper white on incomplete or movie frames. The
operator can check for actual world HDR in the mod's `present scene`
log and the stream's capture format. Rayblaster's live lab fixtures
verified both ports at the native iPhone mode of 2868×1320 at 120 Hz.
Unity's distinct 3036×1320 scene alias is currently qualified only for
that measured output mode. The 1080p-class setting in Quiver for iOS
preserves the phone's aspect ratio and requests a different width.
The lab verifies HDR from the game into Gamescope. The phone client
can separately show `HDR10 · PQ` in its full stream statistics.

Unity r113 negotiated a 2868×1320 HDR lab output and resolved the
engine's 3036×1320 mode alias to it. During the disclaimer, the trace
recorded the signed Bink quad writing a 1920×1080 RGBA8 texture. The
signed opaque final copy read that same texture in the same frame and
wrote to the private 2868×1320 buffer. Its original viewport was
956×1320 starting at x=956, which matched the visible squeeze. The
mono-stream correction fits that authored image into a centered
2346.67×1320 viewport, clears the side bars and restores the original
viewport before the subsequent native HUD. The same guarded copy can
fill the phone canvas for a source that already matches the full
logical extent. Both cases require the exact malformed viewport,
current target and compatible scissor; intentionally fitted draws
retain their existing geometry.

The r113 Unity vault trace also shows why moving the swapchain alone
can leave the world at paper white. Its tone map, colour grade and
native HUD were still 1920×1080 after the logical game buffer reached
2868×1320. Once Unity's borderless mono stream carrier has settled,
the mod asks the game to use that verified native display size
through the existing window-thread Settings::Apply path. It uses the
mode list's alias, keeps the game's refresh setting and makes one
request per native extent, with the normal retry while the game is
busy. The HDR pass still requires the separately witnessed matching
scene and HUD graph. Gaslight keeps its ordinary native mode selection.

After the mode request, the r114 vault trace measured a 3036×1320 tone,
grade and multisampled HUD feeding the signed full-width 2868×1320 final
copy. The HDR path uses the native final-copy vertex shader and UVs to
filter the composed scene and HUD horizontally in linear light. This
keeps the game's clip transform. It falls back to the completed SDR
frame at paper white if any frame, extent or resource check fails.
The software D3D11 fixture compared both normal and reflected final-copy
UVs with a CPU area filter. All 432 white HUD component samples were
202.97 nits, and the 99th-percentile absolute error was 0.00433 scRGB.

The r115 Unity movie capture measured 2348 active columns including the
filtered edges of the 2346.67-pixel 16:9 fit. It peaked at 202.45 nits
of luminance. The signed Bink conversion compensates for the same
3036-to-2868 mapping before the native final copy.

By the r115 vault capture, the mod had composed 375 alias HDR frames.
The paired world dump recorded all five signed passes at frame 2091,
and the independent 2868×1320 Gamescope scRGB image peaked at 999.375
nits. The r138 Gaslight lab used the same physical mode with its
same-size scene graph. Its raw Whitechapel image peaked at 854.85 nits,
and the rendered Evie menu reached 999.375 nits.

The separate `[hdr] mono_probe=1` and `stream_geometry_probe=1` pair
exercises the same mono stream geometry and DXGI output checks in a
Quiver HDR lab. The experimental layout, frame generation and stereo
paths remain lab-only.

### HDR Super Resolution in a 1080p Quiver stream

The opt-in **HDR Super Resolution** setting uses the same scene evaluator
measured in Unity r98 and Syndicate r133 below. It requires a negotiated
1920×1080 mono HDR stream at 60 or 120 Hz, the native Borderless window,
NVIDIA and game antialiasing Off. Disable ordinary DLSS and its hotkey,
set the FG hotkey to none, and keep the game's resolution and refresh settings. The
stream stays at 1920×1080 when the game begins rendering at 1280×720.

For 2× frame generation, enable FG, use fixed count 2 and turn on the
pre-HUD scene input. Generation starts after HDR SR supplies consecutive
qualified world frames. With Reflex On and the automatic or CPU limiter,
the inline presenter spaces each generated/real pair and applies the real-frame
cap on the CPU. This avoids an extra driver sleep observed on the 120 Hz
stream. Reflex Boost and an explicit driver limiter keep the requested driver
behavior. Other multipliers and Dynamic keep presenting the
real HDR SR image. While DLSS-G initializes, a world frame with a complete
same-frame receipt uses bilinear scaling of its linear FP16 scene, then
composites its normal HUD at 1080p. Movies and incomplete scene receipts
keep the paper-white path. The `hdr_fg_bootstrap_worlds` counter and the
`hdr_spatial_fg_bootstrap` paired dump identify this interval. SR and FG
resume from fresh inputs when initialization completes. At Gaslight’s exact
2868×1320 phone mode, the 1912×880 HDR SR path continues presenting real frames
when FG is selected. Unity uses native HDR at that phone size.

The packaged Gaslight dev.9 and Lumière dev.7 builds were tested with
Reflex On and its automatic limiter. Gaslight r149 presented 78.64 frames/s
in Whitechapel on the 120 Hz lab output, with median generated-to-real and
real-to-generated intervals of 12.74 and 12.63 ms. Lumière r123 presented
60.11 frames/s in Versailles on the 60 Hz output, with median intervals
of 18.98 and 13.99 ms. Earlier builds in these fixtures settled near 20
frames/s before the driver sleep was bypassed for qualified HDR FG.

Tagged FP16 rendered/generated/rendered captures gave a median generated
highlight difference of −1.42% in Gaslight and −0.10% in Lumière. The 95th
percentile absolute difference was 2.77% and 0.49%, respectively. All
selected opaque white HUD samples were 202.97 nits in each leg. Separate
moving-camera controls measured 0.500 of the real-frame displacement in
each game. Switching Gaslight to count 3 in r149 kept the same physical HDR
carrier and advanced SR with zero new FG sources in the sampled interval.

The game starts at its native size while NGX initializes. It also keeps
native HDR if the display, device or backend cannot qualify. If DLSS
feature creation fails after the game changes modes, the same window-thread
settings path requests the native mode again. While switching modes or
on a frame with an incomplete HDR receipt, the completed game image is
shown at paper white. Movies follow that path too. A valid world frame
uses the matching output-resolution HUD when it qualifies, or the
original native HUD layer with spatial filtering.

The private acceptance setup uses the same 1080p/60 HDR lab output and
adds `[hdr] stream_sr=1` to the `mono_probe` and `stream_geometry_probe`
settings. Run `hdr dump world-inputs` after a matching world frame.
Check `hdr` for a successful submission and its HUD path, the raw game
trace for 1280×720 depth and scene stages, and an independent 1920×1080
scRGB capture. The same build with `stream_sr=0` provides the native
HDR control. Gaslight r140 picked the 1280×720 settings row and
allocated 1280×720 render targets, while its first borderless swapchain
resize echoed the 1920×1080 client. The initial implementation kept the
native private buffer and repeated the settings call. The resize now
accepts that first echo only from the game on the owned carrier, after
the game's settings path accepted the request and its version-checked
size, refresh, borderless and antialiasing fields agree. The Quality request
uses the refresh measured on the presenting window's display. A native-size
echo requires that same rate in the accepted request and the game's row. Promotion
expires after 180 Presents if no corresponding buffer commits.

The 2346×1080 iOS 1080p-class mode remains native HDR. Unity also
keeps native HDR at 2868×1320. Unity needs a separate render extent,
motion and signed final-copy test for phone HDR SR.

In Rayblaster lab r140, Syndicate accepted the game's 1280×720 settings
row while the window returned a 1920×1080 buffer size. The original
stream SR candidate retried until it had issued 120 requests with zero
successful evaluations. The guarded resize fix in r142 accepted one
1920×1080 echo from the active Quality request and held the same buffer
generation through 3,156 HDR SR compositions in Whitechapel. A paired
capture recorded 1280×720 scene, grade, DLSS input and HUD textures and
a 1920×1080 DLSS output and physical scRGB frame. The independent
Gamescope capture reached 381.63 nits. The packaged Gaslight dev.7
repeated the result in r143 with 1,644 successful HDR SR submissions
and a 395.33-nit raw output peak.

Lumière dev.6 ran the same physical and logical extents in the Versailles
gallery (Rayblaster r121). The first world capture recorded 597 successful
HDR SR submissions, the output-resolution HUD mirror and a 624.58-nit
peak in the raw Gamescope frame. Native controls in the same fixtures
(Syndicate r141 and Unity r120) matched the same-frame exposed-light and
stock-grade reference in the HDR composition. These were separate launches,
so their peak values do not measure the effect of changing SR on the same pixel.

### Native phone HDR SR investigation

Gaslight dev.8 offers a phone HDR SR prototype, using the existing
HDR Super Resolution opt-in on an exact 2868×1320 at 120 Hz negotiated
mono stream. The established 1920×1080 at 60 Hz stream route remains
available. The Gaslight-only disposable lab diagnostic adds `stream_sr_phone_probe=1` beside
`mono_probe=1`, `stream_geometry_probe=1` and `stream_sr=1` in
a disposable lab. Use a 2868×1320 at 120 Hz mono HDR display,
`WindowMode=1` and `AntiAliasingMode=0` with the saved mode at
2868×1320 at 120 Hz. Keep ordinary SR, FG and stereo off. The phone
diagnostic leaves the existing game mode floor in place. Syndicate
r22/r47 measured a working 1721×792 SDR render at scale 0.600 on that
desktop shape, and r66 measured the same floor with a window at the
native extent. Gaslight r138 attested a native 2868×1320 world frame
(`receipt=31`, HDR output Vulkan format 97 under Gamescope). At the
Quality ratio both axes calculate to 1912×880. Rayblaster r144
confirmed the 1912×880 borderless startup split at 120 Hz. The same run
held one HDR generation through 925 successful SR submissions by the
paired Whitechapel capture. Gamescope independently reported a full-width
2868×1320 scRGB frame peaking at 731.57 nits. The paired physical output
peaked at 719.86 nits and matched the independently recomposed scene
within 0.077 nit at the 99th percentile. Opaque white HUD samples held
202.97 nits. The earlier Animus loading capture reached 967.99 nits.
Gaslight dev.8 repeated the result in r146. A settled Gamescope capture
peaked at 827.38 nits. The paired scene and HUD passed the same numerical
composition checks. A controlled 650 ms camera pan kept the original HDR
generation and continued to submit evaluated frames. Its startup movie
stayed at or below 202.97 nits. An on-device iPhone playback check remains
separate from the lab capture.

The carrier pins that render/output pair at creation, checks the
monitor-filling client and actual refresh again before committing a
resize, and asks the game for the exact mapped 1912×880 at 120 Hz
mode. The signed settings request must agree before a native-size
ResizeBuffers echo can create the logical split. After a rejected
mapping or expired request the mode goes back to native. A frame with
an incomplete scene/NGX receipt uses the completed game image at
paper white. The spatial fallback shader normalizes its sample centres
using the actual output extent. The full-SBS experiment and HDR FG
keep their own 1080p boundaries.

For a live trace, verify the selected 1912×880 at 120 Hz game row and
the 2868×1320 Vulkan scRGB carrier independently. In one settled world
frame verify the full logical viewport and the exact exposure/bloom
and FP16 tone-map input, both grade/copy targets, the 2× MSAA native
HUD or its witnessed 2868×1320 mirror, and the final logical copy. The
deferred LinearDepth draw must read render-sized R24 depth, write
1912×880 R32F and have its matching current b2 camera. Check that the
camera inverse dimensions and viewport describe 1912×880. Compare an
exact static and moving submitted SR frame, with a 2868×1320 FP16
readback and fixed HUD positions. The existing SR evaluator uses
render-grid motion vectors and requires fresh history after a movie
or generation change. Verify actual motion across the width, including
the edges, and paper white in a Bink control. This matrix has a separate
native HDR control with `stream_sr=0`. 2346×1080 requires its own
mode-list and trace evidence.

Unity's r114 native HDR graph uses a 3036×1320 alias for tone, grade
and HUD, then the signed full-frame `e3f30cf40f70f0a9` /
`286fe95ae4a8e233` copy into 2868×1320. A separate Unity prototype
must first trace its reduced scene and depth under the actual
scaled mode row. The 2024×880 shape is the arithmetic result of
scaling the native alias by two thirds. It needs an engine witness.
Use the measured reduced camera/ray grid as NGX input, reconstruct
into a 3036×1320 FP16 alias, and compose matching HUD there. Then
qualify and reuse the original final copy's viewport, UV and blend
into 2868×1320, as the native alias path does. Test that private
HDR output against the signed SDR copy and independent physical
readback. Incomplete scene, invalid alias state or movie frames
retain the completed game image as paper white with the native fit.

### Native desktop lab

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

Unity r105 frame 30 traced the narrow startup copy before the native
mode request. The signed Bink quad fills its 1920×1080 RGBA8 target.
The next signed Unity copy reads that exact target at t0 and uses a
426×720 viewport at x=426 in the 1280×720 logical game buffer with
scissor and blending disabled. That copy misses the same-size guard.
The HDR carrier faithfully presents the narrow logical image.

For the canonical mono HDR split, a full-viewport signed Bink draw with
the verified 1920×1080 luma, 960×540 chroma and 4×4 alpha planes now
provides a one-use source receipt. The following signed opaque copy
must read that exact texture in the same frame and carrier generation.
The fix restores the full viewport for that draw and then restores
the game's viewport. The game still samples its original RGBA texture
with the authored bars and the result of any native Bink fade. The
matched source and diagnostics apply only on the mono path. The existing
same-size copy keeps its requirements, including during native stereo replay.

The paired raw Unity receipts below measure the visible bounding box
using a two-code-value SDR threshold and its corresponding scRGB
threshold at 203-nit paper white. All frames cover the full height.

| Run and observed cue | Logical columns (out of 1280) | Carrier columns (out of 1920) | Status |
|---|---:|---:|---|
| r107 frame 9, early star field | 426–851 | 638–1278 | Blended Bink before native mode, receipt 32 |
| r108 frame 16, early star field | 0–1279 | 0–1919 | Opaque Bink before native mode, receipt 48 |
| r100 frame 78, Ubisoft swirl | 426–851 | 638–1278 | Bink before native mode, receipt 32 |
| r108 frame 81, Ubisoft swirl | 0–1279 | 0–1919 | Opaque Bink before native mode, receipt 48 |
| r108 frame 643, disclaimer | 0–1279 | 0–1919 | Native 1280×720 Bink after mode request, receipt 48 |

The r100 swirl and r107 star field match the corresponding r108 cues
at nearby animation times. Both r108 pre-mode draws logged the guarded
1920→1280 copy, and the later control used the original same-size
repair. The three r108 carrier captures match a bilinear resize and
203-nit SDR conversion of their own logical images within 0.0025, 0.0747
and 0.1000 nits p95 RGB error. The first r108 raw frame arrived after
the brief blended fade. The WineD3D/llvmpipe check used the archived
Bink and final-copy shaders over a synthetic film with authored black
bars. Both the opaque case and a 35% source-alpha fade over a colored
target matched the full native viewport at all 3,686,400 logical RGBA
bytes. A stale or consumed receipt, wrong source/extent, narrow Bink
viewport, narrow scissor or blended final copy declined the fix.
The combined-build fixture also checked that the 1920→1280 movie
exception and observer stay off in native stereo replay, which still
uses the original same-size repair.

On mono Unity, the optional `hdr dump movie` lab command starts
observing at the next frame boundary and pairs the usual raw images
with up to twelve signed Bink and copy states. The log identifies the
frame, generation, source and target, viewport, scissor, blend factors
and whether the copy was corrected. Native HDR SBS uses its existing
`hdr dump stereo` command.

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

The layout-only follow-up `0e8b43f` confirmed the native render size in
Unity r97 and Syndicate r131. Both live settings copies reported
1280×720 at 60 Hz. Unity vault Presents 3784–3785 and Syndicate
Whitechapel Presents 2995–2996 show render-sized linear depth, FP16
tone-map input, grade and return, and the original 2× MSAA HUD. The
pre-hook trace records Unity's malformed x=426, width=426 final viewport
on its 1280×720 buffer. The mod log records the exact viewport repair,
and the final readback confirms the full-width image. Syndicate's final
viewport already fills the logical target and needs no repair.

Paired 1920×1080 physical scRGB readbacks cover all 240 columns in each
outer edge band in both games. The world comparison to the corresponding
spatial SDR reference reached 0.068 SDR-code p99 error in Unity
(frame 3577) and 0.216 in Syndicate (frame 2784). The title comparisons
reached 0.087 and 0.094 SDR-code p99 error. Peak paper white was 202.97
nits. Quiver independently recorded both games and the output in HDR
with FP16 scRGB swapchains. DLSS remained off in all four captures.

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
It resets after a generation change, an evaluation gap or a camera
teleport. Until Gaslight dev.14 and Lumière dev.11 it used zero jitter. The gain guide and mirrored
HUD are applied at output size before scaling to scRGB.

The `hdr` status distinguishes successful HDR SR frames from the spatial
fallback and records the current rejection reason. A successful world
inputs dump adds the normalized render input, output gain guide, NGX
output and resolved native HUD to the same logical and physical frame
receipt. The dump reports the associated SR frame, generation and
history reset. The shaders passed independently with software D3D11.

Gaslight r132 established the first licensed negative control. The
1280×720 → 1920×1080 NGX feature was created with flags `0xb`. The
Whitechapel world trace showed the complete scene chain (mask 31) at
1280×720, but the output HUD mirror was unavailable and evaluation
stayed at zero. The full-width game image still presented in scRGB at
paper white. The opening Bink sequence also stayed at about 203 nits
without an evaluation.

`[hdr] sr_spatial_hud_probe=1` allows a separate qualification of the
evaluator when the mirror is unavailable. The signed original HUD
composite snapshots both native 1280×720 MSAA samples before the game
can reuse the texture. The output pass bilinearly samples their RGBA
average at 1920×1080 and applies the same HDR overlay composition and
203-nit paper white. The option keeps preferring the qualified native
output-size mirror when it exists. The immutable dump identifies
`spatial_native` or `output_mirror` and uses the corresponding
render-sized or output-sized resolved HUD file. A successful spatial
diagnostic establishes HDR evaluation with the game's native overlay.
The output-resolution HUD mirror still requires its own live witness.

Gaslight r133 tested signed build `a93c503` in Whitechapel with the
spatial HUD probe enabled. Live status at carrier frame 2958 recorded
1,171 composed and 1,171 successful DXGI Present submissions. The
complete scene receipt was 31, with SR frame 2955, generation 3 and
history reset off. The same-frame logical, physical, exposed, grade,
normalized NGX input, gain, NGX output and resolved 1280×720 HUD images
were captured. Independent CPU composition measured p99 absolute error
of 0.089 nit at the prefilter, 0.076 nit in clear-HUD output, and
0.192 nit over the overlay using its quantized resolve. All 1,110
opaque white HUD pixels were 202.96875 nits. The physical image reached
419.85 nits of BT.709 luminance. An adjacent Quiver WSI capture confirmed
1920×1080 FP16 scRGB, at 442.98 nits peak in that later frame.

Carrier frame 3472 was captured during a shallow analog-stick camera
pan. The dump still reports receipt 31, a successful spatial HUD path
and no history reset. Five textured regions shifted 5–6 horizontal
pixels relative to the static frame. The same-frame physical image
reached 368.66 nits of luminance, and the clear-HUD and overlay
composition errors were 0.074 and 0.166 nit p99. The opening Bink
control completed at 202.97 nits with zero HDR SR submissions.

Lumière r98 used the same signed `a93c503` build in the candlelit
vault. The static capture at carrier frame 2557 (SR frame 2554,
generation 3) recorded the complete scene receipt 31 and all eight
same-frame images. The prefilter, clear-HUD output and visible-HUD
composition errors were 0.011, 0.012 and 0.059 nit p99. The exact
physical image measured 908.56 nits peak luminance, with 100 luminance
pixels above paper white. The adjacent independent scRGB readback
measured 900.98 nits. The resolved HUD source was 1280×720, and opaque
white measured 202.97 nits. The opening Bink capture retained its SDR
appearance at 202.97 nits, with 0.111 SDR-code p99 error and zero HDR SR
submissions during that opening movie. The later title capture also
filled the output at paper white, with 0.088 SDR-code p99 error.

During the short camera pan, carrier frame 2958 held the same
generation with a non-reset SR evaluation. A region of vault
architecture moved about two pixels horizontally and three vertically
relative to the static shot. The paired physical image reached 935.10
nits of luminance and the adjacent scRGB readback reached 952.49 nits.
Prefilter, clear-HUD and overlay errors were 0.010, 0.010 and 0.059 nit
p99. Opaque HUD white was still 202.97 nits.

Both ports qualify HDR Super Resolution with a spatial native HUD, and
with the output-size HUD mirror (Unity as measured below; Syndicate since
dev.15, next section).

## Camera jitter in HDR, and the HUD at output size

**Jitter.** Until Gaslight dev.14 and Lumière dev.11, HDR DLSS and DLAA ran
with a still camera, so every frame sampled the same points and edges kept
their stair-steps until the camera moved (reported from a real session at
5120×1440 DLAA). HDR now uses the SDR path's jitter. Each camera record
keeps the offset it was drawn with; NGX, the motion pass, the HUD gain guide
and the HDR frame generation inputs use that offset, and the game gets the
unjittered camera back before it draws the HUD.

- Syndicate (live, framework, 1920×1080 DLAA, r31): about 24,000
  evaluations, 0 failures. With the camera held still by aiming, rooflines,
  railings and arches are broken dashes with `[upscaler] jitter=0` and
  solid lines with `jitter=1` (it switches live). HUD areas vary no more
  between frames with jitter (mean 0.73 and 0.72 against 1.14 and 1.04).
  [Jitter off above, on below](img/gaslight-hdr-dlaa-jitter.jpg).
- Unity (live, rayblaster, 2560×1440 Quality, r145): 4,831 evaluations, 0
  failures; a door frame, a chandelier and candles are cleaner. The minimap
  is equally steady (0.121 against 0.122). At 5120×1440 DLAA (r146): 3,752
  evaluations, 0 failures.

**HUD.** The mirror repeats the game's HUD draws on an output-size 2× MSAA
target. One refused draw or clear puts the whole frame on `spatial_native`:
the HUD at render size, scaled up. In Syndicate that was every frame below
100 % (r32), because its one-slice array colour view was only accepted for
Unity. That view, shader pairs outside the known list, and plain and
instanced draws are now mirrored too.

- Syndicate (1280×720 to 1920×1080, r35): 1,685 of 1,745 frames mirrored
  across play, the map, the zoomed map, pause and inventory. The four screens
  match a DLAA reference (r36) side by side.
  [Scaled HUD left, output-size HUD right](img/gaslight-hdr-hud-size.jpg).
- Unity: 4,678 of 4,823 frames (1707×960 to 2560×1440, r145) and 1,557 of
  1,565 (3413×960 to 5120×1440, r147).

`hdr` reports the count as `mirrored`. A frame that falls back shows the
scaled HUD for that frame.

Syndicate's eagle vision and Unity's full map were left out until Gaslight
dev.16 and Lumière dev.13; see the next section.

**HDR frame generation** (the 1080p stream path, off by default) was
launched 15 times with this build. 14 started normally with the mirrored
HUD and jitter, 0 DLSS failures (r41, r42, r44, r46, r48, r66-r72, r74,
r76). One froze before the world (r39): `NVSDK_NGX_D3D12_Init` had not
returned when the game stopped five seconds later. That call takes about
6.3 s instead of 0.3 s on the first launch in a fresh container, with
dev.14 too; r39 was the first launch with frame generation that night. Dev.14
started 7 times out of 7. The cause is open.

**Not checked:** these fixes on a physical monitor (the fault was reported from
one, in Syndicate), a stream, and fast camera motion beyond a few frames.

### Full-screen filters

In a normal frame the game grades the scene, copies the graded image back to
the tone-map target with a plain copy (`286fe95a`) and draws the HUD on it.
Eagle vision, Unity's map and the fades draw a filter shader in place of that
copy, or several filters back and forth between the two textures. The port
took such a frame for a menu: paper white, no DLSS, the HUD scaled up.

DLSS now runs on the unfiltered scene, and the game's own pixel shader runs
again at output size on the result. Its input is in display code values that
continue above 1, so highlights pass through; the result is decoded to linear
light and the HUD is drawn on top (`src/ports/anvil11_hdr_filter.cpp`). The
filter's mask texture and constants are copied at the game's draw. With
upscaling off, the filter also runs over the exposed-light texture.

| Pixel shader | Filter | Seen |
| --- | --- | --- |
| `88136cb38cc19618` | Eagle vision | live, Syndicate |
| `8d904efddae3b016` | Eagle vision with a vignette | shader dump only |
| `b0d6961abb1e5f53` | Unity's map | live |
| `851eff48eb8672cb` | Cross-fade to a stored picture | live, Unity |
| `e3cb46fac391268b` | Fade to a colour, about 1.8 s as the world appears | live, Unity |

- The map is an interface screen, so it stays at paper white; it only gains
  DLSS and the output-size HUD.
- The cross-fade's shader clamps to 1, so the port runs its own copy of that
  formula without the clamp.
- A filter that isn't in the table is logged once with its hash. If it stands
  in for the copy, the frame keeps the paper-white path; after a copy it stays
  part of the graded image, as before.

Live checks:

- Syndicate, 1280×720 to 1920×1080 (framework). Before (r79): receipt 19, no
  DLSS, stair-steps. After (r80): receipt 31, DLSS evaluated, output-size HUD.
  Two stills two seconds apart differ by 1-4 levels once the idle camera's
  4-pixel sway is aligned, so the picture doesn't shimmer. With upscaling off
  (r81): receipt 31, highlights kept.
- Unity, 2560×1440 (rayblaster). Before (r148): the map had receipt 19 and no
  DLSS. After: receipt 31 at Quality (r149, r150) and at DLAA (r151), 0 DLSS
  failures, and play returns to normal when the map closes.

## Frame generation on a desktop HDR monitor

Since Gaslight dev.17 and Lumière dev.14, `[fg] enabled=1` works with
`[hdr] desktop=1` at any size and DLSS quality, and switches live. It shares
Pharos's present thread (docs/FRAME_GENERATION.md) and not the 1080p stream's
inline path.

- `prepare_present` draws the finished frame, HUD included, into a proxy texture
  instead of the swapchain's buffer (`fg12_ensure_proxy`, scRGB FP16).
- DLSS-G gets that frame, the scene without the HUD, and the depth, motion and
  camera of the HDR DLSS evaluation. Both images are PQ-encoded first, because
  DLSS-G doesn't take linear scRGB.
- The present thread shows the generated frame, waits half an interval, then
  shows the rendered one. The game's thread doesn't wait for either.
- A frame without DLSS or without a world image is shown alone. Any Present
  outside this path waits for the thread first, and a resize drops the proxy.
- The game's calls on the immediate context wait while the thread uses it
  (`src/core/ctxgate.h`).
- `auto_cap_lag` holds the rendered rate a little below the maximum, as in Pharos.

Live, Syndicate at 5120×1440, 240 Hz HDR10 (headless gamescope, RTX 5090),
standing in a street, `count=2`:

| Upscaling | FG off | FG on (rendered + generated) | Run |
| --- | --- | --- | --- |
| DLAA | 147 fps, GPU 88 % | 90 + 90 fps, GPU 78-83 % | r151 |
| Quality (3413×960) | 151 fps, GPU 80 % | 101 + 101 fps, GPU 77 % | r162 |

- Time between Presents at Quality: median 4.96 ms, p95 5.76, p99 6.68; while
  turning, p99 7.04.
- Eagle vision, the map and returning to play keep generating. Quitting while
  frames were being generated took 2.2 s.
- Unity at 2560×1440, 120 Hz, Quality (r154, r155): about 59 + 59 fps, no dropped
  frames. In photos of only the generated frames in motion, the HUD is sharp;
  thin hair has faint dotted edges.
- The first DLSS-G start in a fresh container takes 7-8 s (0.4 s later). The
  picture is scaled without DLSS until then.

**Not checked:** HDR frame generation on a physical monitor, in either game, and how
it feels to play.

## Frame rate below 100 % in HDR

From Gaslight dev.15 and Lumière dev.12, the output-size HUD cost a lot of CPU
time in Syndicate. The HUD mirror must know when a recorded command list touches
the HUD's textures, and it read the bound targets back at each of about 12,900
recorded draws per frame, under one lock shared by about nine recording threads.
Measured in one scene, 5120×1440 HDR, Quality, FG off:

| Build | Rate | GPU |
| --- | --- | --- |
| The mirror as in dev.16 (r152) | 87 fps | 50 % |
| Without the lock (r155) | 116 fps | 62 % |
| Targets noted when they are bound (r161) | 150 fps | 80-88 % |
| Mirror off, for comparison (r161) | 154 fps | 76 % |
| SDR Quality (r154) | 148 fps | 63 % |

The adjusted camera for the HUD is also copied once per upload instead of once
per draw (1 instead of 40 a frame), which saves GPU work. Unity uses the same
code; its gain wasn't measured.

## Frame generation interoperability

The mono HDR FG lab adapter uses the Pharos and Aegis
`fg_color::Converter` and inline `fg12_present` backend. Enable
`[hdr] fg_probe=1` alongside `mono_probe=1`, `sr_layout_probe=1` and
`sr_eval_probe=1` at startup. Use `[fg] enabled=1`, `hudless=1` and
`toggle_key=none` with the existing mono HDR SR settings. `hdr` reports
`hdr_fg_sources` for frames handed to the backend and
`hdr_fg_spatial_sources` for the subset using spatial HUD sampling. An untagged swapchain
or a missing world packet continues rendering real frames.

The adapter requires the negotiated 1920×1080 FP16 scRGB flip carrier,
a successful 1280×720 HDR SR submission and a consecutive camera. It
copies that evaluation's R32F reversed depth and RG16F camera motion
before advancing the history. It saves the two-sample HUD selected by
the real frame and converts the pre-HUD SR result from paper-white units (203 nits) to
scRGB (80 nits per unit). The common converter encodes that world image
to RGB10A2 PQ with Rec. 2020 primaries. DLSS-G receives identical
encoded pixels in its backbuffer and HUD-less inputs with the HDR flag.
The original composed real frame stays in its own FP16 texture.

Each completed generated image is decoded to scRGB and composited with
the saved HUD, sampling the same current-frame gain guide as the real
present. The output-size mirror has priority. With
`[hdr] sr_spatial_hud_probe=1`, the signed 1280×720 native HUD can qualify
when the mirror does not. Its two samples pass through the same four-texel
bilinear filter on both real and generated frames. A switch between these
paths starts a new FG history. Each physical FG capture records the selected
`hud_path` on every leg and rejects intervals spanning a change. A transparent
HUD returns the decoded FP16 pixel directly.
The inline backend restores the original FP16 picture before presenting
the real frame. Camera resets, missing signed world/HUD draws, failed
Presents, partial updates and output changes break FG history. The
initial valid evaluation after a gap seeds the interpolator.

A CPU-only llvmpipe D3D11 fixture ran the production HLSL and both
Pharos colour conversion command lists on 512 synthetic pixels. A
neutral 811.88-nit real highlight round-tripped to 812.50 nits, and
opaque white HUD measured 202.97 nits on both legs. The fixture used
samples 0 and 1 of the software renderer's four-sample texture and an
identity interpolator between PQ encode and decode. The live 2× HUD,
NGX generation, timing and motion still require physical capture in
each game after both titles pass real HDR SR qualification.

A second software fixture compared both candidate real shaders with the
corresponding shaders in `a93c503`. All 1,152 FP16 pixels per HUD path
matched bit-for-bit, including after restoring the real image. With the PQ
identity interpolator, the maximum generated luma difference was 0.94 nit
in either path. On the 450 spatial edge pixels blending different source
texels, the 99th-percentile difference was 0.79 nit. Substituting the
mirror filter for the spatial filter changed 828 pixels by more than 5 nits.

### First live HDR frame generation comparisons

Signed build `83776d3` created the NVIDIA D3D12 frame-generation
feature in both games on the Rayblaster lab. The logs identify the
1920×1080 FP16 scRGB backbuffer, 1280×720 depth and motion vectors,
RGB10A2 PQ NGX colour surfaces, HDR and HUD-less evaluation, and return
to FP16 scRGB. The armed recorder captured the exact physical buffers
of consecutive successful real, generated and real Presents. The HUD
source was the game's verified 1280×720 spatial layer in every captured
leg. An opening Bink capture in each run showed zero admitted FG
sources and remained at or below 203 nits.

Syndicate r134 Whitechapel preserved stable scene highlights at 2×.
The mask used pixels above 203 nits in both consecutive real frames,
with a separately captured clear-HUD mask. Among 173 stable pixels in
the stationary bracket, generated luminance drift from the real mean
was −0.91% at the median and 2.20% absolute p95. The 1,145 opaque HUD
white pixels measured 202.97 nits in all three frames. During a brief
pan, 253 stable highlight pixels gave −0.75% median and 2.59% absolute
p95, and all 1,133 opaque HUD whites measured 202.97 nits. The generated
peak was 464.30 nits between real peaks of 470.13 and 467.67 nits. The
pan moved the real frames by a median 1.69 pixels in eight usable
textured tiles. This sample qualifies luminosity during camera motion.
A larger displacement is needed to measure interpolation accuracy.

Unity r99's vault bracket peaked at 956.96, 833.58 and 935.42 nits.
All 81 pixels above 203 nits in both real frames stayed above paper
white in the generated frame. The 151 opaque HUD white pixels measured
202.97 nits in every leg. Across the 81 shared highlight pixels, the
median ratio of generated luminance to the two real frames' mean was
92.3%. In five 17×17
candle windows, the generated luma integrated above 203 nits was
86.0–87.1% of the real-frame mean. An unwarped PQ midpoint computed
from the same real images retained 97.5–98.2% in those windows. The
flickering candles provide too few stable pixels to qualify the Unity
scene brightness. The measured local loss also exceeds that midpoint
control, so attribution requires the raw NGX inputs and output and a
static bright fixture.

Unity r100 on signed `29044d0` recorded the inputs and output on
either side of NGX, and the actual FP16 images presented to DXGI. A
separate calibration run used five fixed neutral levels from 101.5 to
812 nits, each at alpha zero and one. In all ten patches, all 1,536
scored pixels per patch were within 3% of the rendered brightness.
The median output-to-input ratio was 1.000 in every patch, and the
physical FP16 image agreed with the decoded PQ value within 1.5 nits.
The backbuffer and HUD-less PQ inputs matched byte for byte. Both
input encoders were within one 10-bit code of the reference.

With the chart removed in the same vault, only 12 of 86 shared bright
pixels met the stability threshold. Five candle apertures retained
89.61–90.37% of their rendered above-paper-white luminance in NGX's
raw PQ output. The conversion into the actual FP16 Present retained
99.925–99.939% of that raw result. This locates the smaller generated
candle highlights in DLSS-G's reconstruction. The chart and the wider
gameplay samples in Whitechapel establish stable HDR transfer.

The r100 camera pan gave 19 textured clear tiles with 3.276 pixels
median end-to-end displacement. The generated frame reached 50.58%
of that motion, against 50% for one generated frame. All 146 measured
opaque HUD white pixels stayed at 202.97 nits. Both rendered endpoints
had above-paper-white pixels, and those pixels had zero overlap.

Unity r112 installed the verified `lab-versailles-cold-r111` fixture
and cold-continued into the sunlit gallery. On the same signed
`29044d0` build, the stationary natural 2× bracket had 3,434 stable
highlight pixels out of 3,439 pixels above paper white in both
rendered endpoints. The generated image differed from their mean by
−0.117% at the median and 0.510% absolute p95. The 149 opaque HUD
white pixels measured 202.97 nits in all three frames. Over the
stable scene cohort, raw NGX PQ retained 99.923% of the rendered
luminance and the physical scRGB result retained 99.886%. The mean
absolute difference between decoded NGX and the physical image was
0.090 nit. The three physical peaks were 729.56, 720.77 and 729.12 nits.
The 1,636 stable sunlit floor pixels gave −0.099% median and 0.462%
absolute p95 drift. This measured daylight scene gives a natural Unity
brightness control alongside the smaller dynamic vault candle sample.

## HDR Super Resolution colour stages

The isolated SR shader bundle prepares the same bounded highlight gain
as the mono HDR prototype before reconstruction. `prefilter` takes the
verified exposed FP16 tap at t0 and the raw UNORM pre-HUD graded color
at t1. Both inputs and the private FP16 target have the render extent.
The target's linear Rec.709 RGB uses paper white = 1. The gain is the
shared `highlightGain` ("The highlight curve" above): one gain per
channel, equal for neutral light. Nonpositive light and NaN keep gain at
1, and positive infinity is bounded at the configured peak ratio.

`prepareGainGuide` reads that same grade at t1 and the exact prefiltered
FP16 SR input at t2. It computes an RGB ratio between their spatial
footprints at output size. The prefilter gain can differ per channel,
and spatial filtering can mix differently colored texels with different
gains. Guide channels
are bounded to `[1, peak / paper white]` and near-zero references use 1.
The software control uses output pixel centers and zero render-pixel
offset; live frames pass the jitter as that offset.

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
existing completed SDR path. The one-lane HDR evaluation probe above
uses the same shader kernels.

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
shader math and resource bindings through D3D11.

A separate llvmpipe fixture exercised the spatial HUD present shader.
The MSAA lanes beyond the first two contained the opposite values.
The 1280×720 to 1920×1080 output preserved white at 202.96875 nits
with p99 error of 0.032 nit against the bilinear CPU reference. Its
unscaled native output matched all 16,588,800 baseline FP16 bytes.

### Native HUD admission evidence

The Unity r76 cap-001 and cap-002 archives contain the same retail
`a73304b265666951` / `5582c8679e5929a4` indexed-indirect HUD pair. The
two archived pixel shader blobs have SHA-256
`c3a5a9540ff3abaed27a4acff09652613398e148f8cd846d796c651c4d5dbd70`.
The pixel shader reads interpolated `v1.xy`, material constants and
exposure at `b2[35].x`. Its bytecode has no pixel-position input and no
read of `b2[32]`, so this signed pair needs no inverse-extent adjustment.

Gaslight Whitechapel r131 frames 2995/2996 show 46 actual HUD writes
per frame across the eight verified pairs. r132 frames 3084/3085 show
49 writes per frame across the same pairs, all immediate. Both runs use
one 1280×720 2× MSAA depth resource with format 44 and view format 45,
zero read-only flags, a full depth/stencil clear and a later stencil-only
clear. The existing DSV trace field `slice` stores those view flags. It
does not distinguish a `Texture2DMS` view from a `Texture2DMSArray`
view. The r133 HDR diagnostics identified a `Texture2DMSArray` DSV
with first slice zero, one slice and sample quality zero. The guard
required a `Texture2DMS` DSV, and Whitechapel frames 2880 and 3000
still counted 49 depth rejections each with zero deferred-list
rejections. `ExecuteCommandList n=0`
also records the trace event count, separate from the mirror's own write
receipt. The HDR HUD admission rules for depth and deferred writes stay
as before. When the signed composite cannot expose the mirror, the first
occurrence of each missing prerequisite per generation now records the
native resource match, both clear receipts, mirrored draw count, twin,
previous composite frame and invalidation flags.

Syndicate r133 logged the exact Evie-menu rejection at frame 987 of
generation 3. The DSV was `Texture2DMSArray` with first slice 0, one
slice and flags 0, backed by a single-mip, single-layer 1280×720
texture with two samples at quality 0. The resource was
`R24G8_TYPELESS` and the view `D24_UNORM_S8_UINT`. Unity r98's title
diagnostic captured the equivalent shape at frame 1196 of generation 3
with resource `R32G8X24_TYPELESS` and view `D32_FLOAT_S8X24_UINT`.
Both array views cover the same sole subresource as the corresponding
plain multisampled view. The HUD mirror accepts the measured format
pair for each title in draw and clear. The private depth twin remains a
plain view of its sole subresource. These captures used `spatial_native`
for HDR SR.
Unity r106 then reached the verified array DSV but rejected the color
clear's RTV. Its log recorded `Texture2DMSArray` (dimension 7),
`R8G8B8A8_UNORM` (format 28), first slice 0 and one slice. The mirror
had both depth/stencil clear bits and zero deferred or depth rejection
counters. Unity now accepts that view on its already witnessed native
single-layer RGBA8 MSAA 2x texture in both the clear and draw paths.
The viewport, scissor, camera, texture identity and deferred-writer
checks still apply.
The software fixture accepts the exact 2x description and rejects altered
formats, extents, sample counts, slices and usage. The local software device
exposes 4x MSAA, where both real RTV types resolved an identical 3,686,400-byte
clear. It verifies the driver alias semantics separately from the 2x guard.
[Color view checks](../src/ports/anvil11_hdr_hud_views.h)

Unity r109 verified the output-size HUD using signed `ef0eef7`. The
vault ran HDR DLSS at 1280×720 over a 1920×1080 scRGB carrier. Identical
frame stamps tie the evaluated world, the resolved 1920×1080 RGBA8
HUD and the physical image together at carrier frame 3472 (SR frame 3469,
generation 3). The prefilter, clear-HUD output and visible overlay
matched their references within 0.009, 0.010 and 0.070 nit p99. The
253 sampled opaque white pixels stayed within 0.032 nit of 203-nit
paper white. The actual world measured 844.67 nits peak luminance.
The same run's separate Quiver capture confirmed a 1920×1080 FP16
scRGB output. This qualifies Unity's full-output HUD mirror. The
Syndicate measurements above characterize the spatial HUD path.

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
    src/ports/anvil11_hdr_{stereo,compose,output,sr_shaders}.cpp \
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
format, DXGI color space, pair order, frame and recorder serial. If
`sdr_references=true`, the matching `-left-sdr.raw` and `-right-sdr.raw` retain
the complete logical RGBA8 output for each optical eye, with DXGI format 28,
7680 bytes per row and original alpha. The left reference is staged before
replay. The right is staged after its qualified final copy and before the left
buffer is restored. Bink stages one authored logical image and writes it into
both reference files. The same successful Present commits the raw HDR and SDR
files. A failed optional SDR reference leaves an otherwise valid HDR pair
available for packing and scanout checks. Match the sidecar and HDR raws to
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
require the external acceptance capture. The cumulative fixture also verifies
that the two current RGBA8 references survive an overwrite of the shared
logical buffer, that the movie reference duplicates exactly and that a stale
reference stamp skips the SDR readback while the real HDR Present succeeds.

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

Rayblaster Unity r103 reached the HDR startup check and then fell back to SDR.
Its mod log reported that D3DCompile rejected the Quiver fallback shader's
local name `point`, which is an HLSL keyword. Both stereo fallback sources
now share their exact runtime declarations with the software fixture. The
fixture loads `d3dcompiler_47.dll` through the same entry point as the mod and
compiles the two fallback shaders and all 12 other HDR runtime entry points
before exercising packing. [Runtime shader declarations](../src/ports/anvil11_hdr_runtime_shaders.h)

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
Compare a recognizable film cue with the full-width reference to verify its
proportions. An upstream squeezed movie can match the two paper-white
references exactly because the packer faithfully copies the logical image.
The raw sidecar from `shot --hdr` has a capture request number. Compare the
actual pixels to associate it with a renderer Present and record a standalone
WSI witness if the raw images came from different frames. At teardown take down
only this run and restore the saved display geometry, fullscreen and HDR flags,
entire environment and exact cloned INI. Confirm they match the saved baseline
before releasing the lab. Syndicate can repeat the same geometry in the existing
`gaslight` lab using `seq4-evie` and its cloned `AC.ini`.

Gaslight r135 negotiated a 3840×1080 FP16 scRGB flip surface with its known
1600×900 startup placeholder. The active display's preferred-mode hook then
reported 1920×1080. The game nevertheless positioned a 2560×1080 client before
its first `ResizeTarget` at `0x1d71afb`, then requested a 2560×1080 render
buffer and retired HDR. The startup `GetDisplayModeList` fill at `0x1d35bde`
had exposed 2560×1080 as an available mode between the native eye and the
full-width carrier. The earlier r127 SDR fixture ran at 2560×720 physical and
1280×720 per eye. Neither the reported preferred mode nor the settled raw
client extent establishes what r135's startup renderer selected.

The follow-up changes only the verified startup mode-list caller of the
Gaslight HDR headless fixture. On the output that just negotiated the exact
HDR carrier, it presents the witnessed 2560×1080 game-side candidate as the
equivalent 1920×1080 eye at 60 Hz. The original ordering and count are
preserved. The adjacent physical `GetDesc` continues to identify the output
using its real rectangle, as observed in the r121 disassembly. The software
test checks the one-entry change and rejects smaller outputs, absent carrier
modes and mismatched timings. Live acceptance requires a signed startup mode
receipt, the game's native 1920×1080 resize and matching world color/camera
inputs, and the actual 3840×1080 FP16 scRGB pair on Quiver. [Mode fit](../src/ports/anvil11_hdr_gaslight_modes.h)

Gaslight r136 reached the mode-list hook but its initial fingerprint declined
the call. The recorded fill uses `41 ff 52 40` at `0x1d35bda`, returning at
`0x1d35bde`. The adjacent output descriptor passes `[rbp+0x10]`, where the
earlier r121 sample used `[rbp-0x50]`. The follow-up verifies the exact byte
windows from r136 around both sites. The count-only call, neighboring return,
changed vtable slot and earlier adjacent stack layout still fail the check.
The r136 mode list never entered the fit, so live mode selection and native
eye rendering still need the next run. [Live-byte guards](../src/ports/anvil11_hdr_gaslight_modes.h)

#### Live HDR SBS results

Unity r104 tested signed `0da0b89`. On successful Present 8015,
the two independent 1920×1080 FP16 vault eyes packed bit for bit
into the 3840×1080 physical buffer. The optical sources differed in
1,773,883 RGB pixels. Phase correlation in two neighboring textured
tiles measured about 13 pixels of horizontal disparity with less than
0.06 pixel of vertical offset. A bounded render trace from the same
vault scene recorded full-size tone-map, colour-balance and HUD-composite
draws. Both eyes reached 999.38 nits peak luminance, and a selected scene region included
78 and 93 pixels above 205 nits. On 166 registered neutral HUD pixels
per eye, the 203-nit paper-white mapping reproduced the same-eye SDR
reference within 0.126 nit p95 channel error. The measured marks were
around 192.45 nits because the source codes were off-white. An adjacent
independent Gamescope capture confirmed both visible panes in full-size
FP16 scRGB, Vulkan format 97 and colour space 1000104002.

The actual r104 Bink Present 83 carried two bit-identical copies of
the single authored movie. Both peaked at 202.97 nits, and the
paper-white comparison reached 0.025 SDR-code p99 error. The captured Ubisoft globe
occupied roughly 105×107 pixels at the 35-nit contour, and visible
content reached both frame edges. The side trace recorded 1920×1080
luma and 960×540 chroma, then the original final-copy viewport
`[640,0,640,1080]`. The mod log records the exact repair to a
1920×1080 copy. This sample establishes the Ubisoft globe's framing.
The separate NVIDIA-logo cue was outside the captured frame.

Syndicate r135 negotiated the same 3840×1080 FP16 carrier with its
1600×900 startup placeholder. The game's preferred-mode query reported
the 1920×1080 eye, and both saved mode copies selected 1920×1080. The
actual borderless window nevertheless moved to x=640 and resized to
2560×1080 before `ResizeTarget` echoed that extent. The HDR admission
guard retired the carrier at that engine resize. Quiver subsequently
reported the 3840×1080 SDR image. The startup trace distinguishes the
engine's unexpected eye-size decision from display HDR negotiation.

The r136 startup-mode candidate stopped at its executable signature
check. The live byte receipt showed the expected list-fill call and a
different adjacent output-query sequence. Signed `f909b81` checks those
actual bytes. On r137 its guarded mode list mapped the one 2560×1080
alternate to the existing 1920×1080 eye while preserving 33 entries.
Both observed `ResizeTarget` calls mapped the 1920×1080 eye to the
physical 3840×1080 carrier. Read-only engine fields confirmed native
mode, render and fitted extents of 1920×1080, an origin of [0,0], and
an aspect ratio of 1.77777779. The eye size therefore agrees across the
game settings, the camera and the render graph.

The r137 Whitechapel pair at Present 3637 matched its physical pack bit
for bit. The independent 1920×1080 eyes differed in 2,051,575 RGB
pixels and reached 778.88 and 663.92 nits. The registered scene
regions contained 163 and 137 pixels above 205 nits. Disparity varied
by scene depth. Horizontal phase medians were 19.94 pixels on the
distant façade, 11.93 on the side wall and 7.97 on cobblestones, with
median vertical movement below 0.004 pixel in each group. The bounded
trace recorded two tone maps, two colour-balance and two HUD composite
draws. The 671 and 673 registered white HUD pixels measured 202.97
nits median in the left and right eyes, with 0.813-nit p95 channel
error against the same-eye references. Independent adjacent Quiver
readback verified visible panes on the 3840×1080 FP16 scRGB output.

The exact r137 Bink disclaimer at Present 1533 duplicated into both
panes at 202.97-nit peak, with SDR-code round-trip error below 0.094
at the worst pixel. In a separate same-run Ubisoft gear image, the
fitted outer width-to-height ratio was 1.00397 versus 1.00451 in the
archived SDR run r127. The red title lettering occupied 27.656% of
each eye's width versus 27.734% in r127. The film trace uses native
1920×1080 luma and 960×540 chroma and fills its logical eye.

Both live HDR stereo runs used native rendering and real frames. The
original lab settings were verified after each run.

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
    src/ports/anvil11_hdr_{compose,scene,sr_shaders}.cpp src/world/lodpatch.cpp \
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

The highlight curve has its own scorer. `DUMP` is a folder from `hdr dump
world-inputs`, with `hdr-exposed.bin` and `hdr-grade.bin`. The previews
contain game images, so keep them in `build/`.

```bash
qa=tools/interop-test/anvil11_hdr_curve_qa.py
python3 $qa table
python3 $qa captures DUMP...
python3 $qa preview build/hdr-curve/preview DUMP...
python3 $qa synthetic build/hdr-curve/synthetic DUMP...
xvfb-run -a wine build/hdr-probe/compose.exe --paths DUMP/hdr-exposed.bin DUMP/hdr-grade.bin build/hdr-probe/paths.fp16 203 1000
python3 $qa paths DUMP build/hdr-probe/paths.fp16 203 1000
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
on the next poll or status request). The capture requires a qualified mono HDR
FG Present path. With SDR or real-only HDR, the request expires without an HDR group.

A CPU-only fixture exercises the output writer with padded rows, signed scRGB,
complete 2× through 6× sequences and rejected gaps. It creates a new output
directory, with a synthetic 4× group for decoder checks.

```sh
x86_64-w64-mingw32-g++ -std=c++20 -O2 -Isrc -static \
    tools/interop-test/fg_hdr_capture_files_test.cpp -ladvapi32 -o fg-hdr-files.exe
wine fg-hdr-files.exe cpu-fg-group
```

### Mono FG PQ boundary evidence

A lab-only `fg-hdr-capture arm-pq` extends the existing contiguous physical R/G…/R interval with the
pre-encode FP16 HUD-less world and the actual RGB10A2 NGX Backbuffer and HUDLess parameter resources
at both endpoints. D3D11 copies precede the shared D3D11→D3D12 fence. Each generated RGB10A2 copy
follows the corresponding D3D12 completion fence and precedes the decoder and HUD pass. The recorder
requires a genuine evaluating inline HDR adapter with stock parameters, a single device and successful
physical Presents. Serial, generation, physical submission sequence, SHA-256 and exact resource format
join each tight little-endian dump to the presentation bracket. Wait for `fg-hdr-capture status` to say
`saved`. A timeout, gap, resize or unsuccessful Present discards the interval. The physical and boundary
readbacks share a 224 MiB budget and map at most one staging image per subsequent poll.

For an independent transfer control, `fg-hdr-capture arm-pq-chart` inserts five neutral 96×96 patches
centered on the screen at 101.5/203/406/609/812 nits. Each patch has alpha 0 on its top half and 1 on
its bottom half. The chart uses a private copy of the SR output for both real presentation and FG, leaves
normal motion/depth and the real HUD in place, and lasts at most eight source frames. Hold a stationary
game camera. FG resets history at entry and exit. This stimulus is synthetic. Use a separate `arm-pq`
bracket for native materials. An ordinary `arm` captures only the physical bracket.

Run `python tools/interop-test/fg_hdr_pq_grade.py <copied-group>` locally. The script verifies the two
actual NGX color inputs byte-for-byte, checks both against the independently encoded linear scene
within one PQ code, and reports the physical presentation, raw interpolation and decode closure
separately. On the chart it scores 1,536 interior pixels per patch/alpha half, requiring at least 90%
unobstructed by HUD, 95% within 3% (2 nit absolute floor), and 99% physical-to-decoded agreement
within 1.5 nits per RGB channel. On a natural scene it reports stable endpoint coverage, energy
and clear-pixel decode error as diagnostics. Use the ordinary physical group grader for scene parity.
`python tools/interop-test/fg_hdr_pq_fixture.py` verifies the file/grading pipeline with a CPU-only
packed-10-bit oracle, including injected dimming and mismatched submission metadata.
