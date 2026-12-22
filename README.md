# OpenGL32 Enhancer — ReShade-style post-processing and real widescreen for OpenGL games

[![Build](https://github.com/ASDAlexander77/opengl32_enhancer/actions/workflows/build.yml/badge.svg)](https://github.com/ASDAlexander77/opengl32_enhancer/actions/workflows/build.yml)

**Add FSR 1 upscaling, SMAA/TAA anti-aliasing, CAS sharpening, noise
reduction, local contrast, bloom, ACES tone mapping and LUT color grading to
old OpenGL games — by dropping one DLL into the game folder. No source code,
no patching, no launcher.**

> **🖥️ Real widescreen for 4:3-only games.** The game's 3D view is widened
> to fill a 16:10 or 16:9 screen — more scene at the sides, nothing stretched —
> while the HUD and menus keep their own shape in the centre. On by default,
> matched to your window's shape automatically. See
> [Display](#display-widescreen-black-bars-and-fullscreen).

> **🧪 Two experimental add-ons, as separate downloads:** play Anachronox in
> **VR** through SteamVR, or run **NVIDIA DLSS 5** on an old OpenGL game. See
> [Add-ons: VR and DLSS 5](#add-ons-vr-and-dlss-5).

It is a drop-in `opengl32.dll` proxy: the DLL exports every function the real
`opengl32.dll` does and forwards each call to the system OpenGL library, while
hooking `wglSwapBuffers` to run a configurable chain of GPU post-process
effects on each frame just before it is presented. Same idea as ReShade or
ENB, built specifically for 32-bit OpenGL titles.

It can also fix how an old game fills a modern screen: real widescreen for
games that only render 4:3, black bars instead of stretching, borderless
fullscreen at the desktop resolution, and supersampling (see
[Display](#display-widescreen-black-bars-and-fullscreen)).

| Before — original game output | After — bloom, tone mapping, grading and sharpening |
| --- | --- |
| ![Original OpenGL game render with no post-processing applied](docs/imgs/enh_off.jpg) | ![The same scene with the OpenGL32 Enhancer post-processing pipeline enabled](docs/imgs/enh_on.jpg) |

## Contents

- [Quick start](#quick-start)
- [Requirements](#requirements)
- [Add-ons: VR and DLSS 5](#add-ons-vr-and-dlss-5)
  - [VR (SteamVR)](#vr-steamvr)
  - [NVIDIA DLSS 5 and DLAA](#nvidia-dlss-5-and-dlaa)
- [Effects](#effects)
  - [The "FX" badge](#the-fx-badge)
  - [Ordering](#ordering)
  - [Choosing an anti-aliasing stage: TAA vs SMAA](#choosing-an-anti-aliasing-stage-taa-vs-smaa)
  - [Choosing a sharpener: sharpen vs FSR vs CAS](#choosing-a-sharpener-sharpen-vs-fsr-vs-cas)
  - [Noise reduction: nr](#noise-reduction-nr)
  - [Ambient occlusion: ssao](#ambient-occlusion-ssao)
  - [Depth of field: dof](#depth-of-field-dof)
  - [Distance fog: fog](#distance-fog-fog)
  - [Light shafts: lightshafts](#light-shafts-lightshafts)
  - [Screen-space reflections: ssr](#screen-space-reflections-ssr)
  - [Camera motion blur: motionblur](#camera-motion-blur-motionblur)
  - [Local contrast: localcontrast](#local-contrast-localcontrast)
  - [Gamma and brightness: gamma](#gamma-and-brightness-gamma)
  - [Example configurations](#example-configurations)
- [Display: widescreen, black bars and fullscreen](#display-widescreen-black-bars-and-fullscreen)
- [Texture effects](#texture-effects)
- [Anisotropic filtering](#anisotropic-filtering)
- [Screenshots and performance stats](#screenshots-and-performance-stats)
- [Tuning settings: the config editor](#tuning-settings-the-config-editor)
  - [Tuning against a real game frame](#tuning-against-a-real-game-frame)
  - [Rendering frames from the command line](#rendering-frames-from-the-command-line)
- [How it works](#how-it-works)
- [Troubleshooting](#troubleshooting)
- [Building from source](#building-from-source)
- [Running the tests](#running-the-tests)
- [Credits](#credits)
- [License](#license)

## Quick start

1. Download `opengl32.dll`, `opengl32_enhancer.ini`, `cyberpunk.cube` and
   `config_editor.exe` from the [latest build artifact(file opengl32_enhancer.zip)](../../releases), or
   [build them yourself](#building-from-source).
2. Copy all four files into the game's folder — the same directory as the
   game's `.exe`. **Not** `system32`.
3. Pick the stages you want: either edit the `effect=` line in
   `opengl32_enhancer.ini` by hand, or run `config_editor.exe` from that folder
   and tune it against a live preview (see
   [the config editor](#tuning-settings-the-config-editor)).
4. Launch the game normally.

**Playing Anachronox?** The Anachronox guide walks through install, widescreen,
tuning and troubleshooting step by step, with before/after screenshots. Read it
[on Steam](https://steamcommunity.com/sharedfiles/filedetails/?id=3843494655) or [on GitHub](docs/steam-guide/guide.md).

Windows loads the `opengl32.dll` sitting next to the game's executable in
preference to the system one, so no installer or injector is involved. To
uninstall, delete the files.

`config_editor.exe` is a standalone tool, never loaded by the game — it ships
in the same folder only because that is where the ini it edits lives. Deleting
it changes nothing about how the DLL behaves.

## Requirements

| | |
| --- | --- |
| **OS** | Windows |
| **Game** | 32-bit, rendering through OpenGL (`opengl32.dll`) |
| **GPU** | Anything supporting OpenGL 4.3 compute shaders |
| **Runtime** | Nothing to install. Both `opengl32.dll` and `config_editor.exe` link the C runtime statically, so no Visual C++ redistributable is needed — the DLL imports only `kernel32` and `user32` |

Direct3D and Vulkan games are not affected — this proxy only sees OpenGL
calls. If the GPU or driver cannot provide GL 4.3 compute, the affected stage
prints a message and disables itself; the game keeps running unmodified.

## Add-ons: VR and DLSS 5

Two prototypes are developed on their own branches and published as
pre-releases. Each is a complete build of this project with one large feature
added, so download one of them *instead of* the regular archive. Both replace
the same `opengl32.dll`, so they cannot be combined.

| Add-on | What it adds | Needs | Download | Source |
| --- | --- | --- | --- | --- |
| **VR** | Play in a SteamVR headset | SteamVR and a headset | [v0.0.9-vr](https://github.com/ASDAlexander77/opengl32_enhancer/releases/tag/v0.0.9-vr) (`opengl32_enhancer_vr.zip`) | [`vr-prototype`](https://github.com/ASDAlexander77/opengl32_enhancer/tree/vr-prototype) |
| **DLSS 5** | NVIDIA DLSS 5 and DLAA stages | An NVIDIA RTX GPU and a recent driver | [v0.0.8-dlss](https://github.com/ASDAlexander77/opengl32_enhancer/releases/tag/v0.0.8-dlss) (`opengl32_enhancer_dlss.zip`) | [`dlss5-prototype`](https://github.com/ASDAlexander77/opengl32_enhancer/tree/dlss5-prototype) |

Newer versions, when there are any, are on the [releases page](https://github.com/ASDAlexander77/opengl32_enhancer/releases)
with a `-vr` or `-dlss` suffix. To install one, unzip everything into the
game's folder. That replaces `opengl32_enhancer.ini`, so back yours up first if
you have changed it.

### VR (SteamVR)

In Anachronox the game world is all around you in stereoscopic 3D: you look
around by moving your head, the HUD and menus appear in both eyes, and the VR
controllers walk, turn, point and click. This full view needs the 1.02 build 46
`anox.exe`. Anything else is shown on a flat screen fixed in the room.

Start SteamVR with the headset connected, then start the game. VR is on in the
archive's ini; `vr=0` turns it off. The controls and every `vr*` setting are
described in the VR section at the end of
[its `opengl32_enhancer.ini`](https://github.com/ASDAlexander77/opengl32_enhancer/blob/vr-prototype/opengl32_enhancer.ini).

**Status: prototype, confirmed in Anachronox on a Meta Quest 3.** No other
headset or game has been tested.

### NVIDIA DLSS 5 and DLAA

This adds two stages for the `effect=` line:

- `dlss5` runs DLSS 5 (DLSS 3D-Guided Neural Rendering) over the finished frame.
- `dlaa` is DLSS used purely for anti-aliasing, at native resolution. Use it in
  place of `taa`, not together with it.

DLSS 5 is 64-bit only, so a separate program, `dlss5_host.exe`, does the work
and shares each frame with the game on the GPU. At 1600x1200 on an RTX 5080,
`dlss5` takes about 2.4 ms per frame and `dlaa` about 0.9 ms. If the host
cannot start, frames are shown without it.

Neither stage is in the default `effect=` line, so add the one you want. The
`dlss5*` settings are described in
[its `opengl32_enhancer.ini`](https://github.com/ASDAlexander77/opengl32_enhancer/blob/dlss5-prototype/opengl32_enhancer.ini).

**Status: prototype.** Only camera movement is tracked, so moving characters
can smear or ghost.

## Effects

The pipeline is a comma-separated list of stages on the `effect=` line in
`opengl32_enhancer.ini`, run left to right in the order written. A stage runs
only if it is named there; omit it (or set `effect=none`) to turn it off.

| Stage | What it does |
| --- | --- |
| `bilinear` | Bilinear rescale (honors `scale`) |
| `nvscaler` | NVIDIA Image Scaling upscaler (honors `scale`) |
| `fsr` | AMD FidelityFX Super Resolution 1 — EASU reconstruction + RCAS sharpening (honors `scale`) |
| `bloom` | Glow on bright highlights |
| `acestonemap` | ACES filmic tone-mapping curve |
| `lutgrading` | 3D-LUT color grading from a `.cube` file |
| `vignette` | Darkens the corners |
| `chromaticaberration` | Lens-style edge fringing |
| `taa` | Temporal anti-aliasing (reprojected, with sub-pixel jitter) |
| `smaa` | Spatial anti-aliasing (SMAA) |
| `cas` | AMD FidelityFX Contrast Adaptive Sharpening (sharpen-only) |
| `sharpen` | NVIDIA Image Scaling adaptive sharpen |
| `nr` | Edge-aware (bilateral) noise reduction |
| `localcontrast` | Local tone/structure boost ("clarity"/"texture") |
| `ssao` | Screen-space ambient occlusion — contact shadows in creases and corners |
| `dof` | Depth of field — blurs whatever is not at the focus distance |
| `fog` | Per-pixel distance fog — fades distance toward a colour |
| `lightshafts` | Volumetric god rays radiating from the brightest thing in frame |
| `ssr` | Screen-space reflections in upward-facing surfaces |
| `motionblur` | Camera motion blur — smears the frame along the camera's own movement |
| `depthvignette` | Darkens by scene depth rather than screen corners (experimental) |
| `gamma` | Gamma / brightness correction — a real curve, so black stays black |
| `dither` | Ordered dither, masks 8-bit banding |
| `invert` | Debug/demo — inverts the image |

Every stage has its own parameters (thresholds, intensity, strength, radius
and so on), each documented inline in `opengl32_enhancer.ini` next to the
value it controls.

A `cyberpunk.cube` LUT — teal-tinted shadows, magenta/pink highlights, boosted
contrast and saturation — ships as the default `lutgrading` look.

### The "FX" badge

Whenever `effect=` lists at least one stage, a small "FX" badge is drawn in
the frame's top-right corner — a quick way to tell "the pipeline ran but the
result looks the same" apart from "the pipeline never ran at all" (wrong ini
path next to the game's `.exe`, the DLL wasn't picked up, or the GPU/driver
can't do GL 4.3 compute), without needing to check the console log. It's on by
default; once you've confirmed things are working, turn it off with
`fxIndicator=0`.

### Ordering

Order matters, and the `effect=` line is the order. Two rules cover most
cases:

- **Tone mapping and grading before the lens stages.** Put `acestonemap` and
  `lutgrading` ahead of `vignette` and `chromaticaberration`, so the LUT
  grades real scene colors rather than colors the lens simulation has already
  darkened.
- **Anti-aliasing before sharpening.** Sharpening after AA recovers detail the
  AA softened; sharpening before it just resharpens edges the AA then
  re-smooths.
- **Noise reduction before sharpening AND before local contrast.** Put `nr`
  early in the chain: sharpening noisy source just resharpens the noise `nr`
  is about to remove, and boosting local contrast (`localcontrast`) on
  still-noisy source makes the noise more visible, not less.

`dither` belongs last, so it dithers the finished image immediately before it
reaches the 8-bit back buffer.

`gamma` is an output correction, so it wants the same end of the chain — after
grading, immediately before `dither`. Putting it early instead is a legitimate
thing to try, using `brightness` as an exposure control feeding `acestonemap`.

### Choosing an anti-aliasing stage: TAA vs SMAA

Both anti-alias, but they fail in opposite situations. Pick based on which
failure mode matters more in a given game, and **don't list both** — they
solve the same problem, so stacking them is wasted GPU time, not better
anti-aliasing.

| | `taa` | `smaa` |
| --- | --- | --- |
| Method | Jitters the projection sub-pixel, then accumulates history reprojected along the camera's motion | Single-frame edge detection + morphological reconstruction |
| Strength | Genuinely resolves detail below one pixel; very effective on static and on camera-moving scenes alike | No motion artifacts at all; consistent during camera movement |
| Weakness | Objects that move under a still camera can still ghost; softens slightly | Purely spatial, so generally blurrier on fine static detail |

`taa` jitters the game's projection by a fraction of a pixel each frame
(`taaJitter`, on by default), so successive frames carry genuinely new
samples rather than the same sample over and over — that is what turns a
temporal blend into real anti-aliasing. It then fetches history from where
each pixel actually *was*, by unprojecting this frame's depth and reprojecting
it through the camera's own movement between the two frames, and clips what
comes back to one standard deviation of the current frame's local
neighbourhood. Pixels the game drew an overlay on are passed through
untouched, so HUD and subtitle text neither ghosts nor softens.

**The limit, plainly: the camera is handled, individual objects are not.**
There are no per-object motion vectors — a `wglSwapBuffers` proxy sees
fixed-function geometry, not per-object transforms, so an object's velocity
does not exist anywhere in the interception surface to be read. A character
walking across an otherwise still frame can therefore still ghost. Turning a
corner cannot.

**Status: confirmed working in Anachronox, partially validated.** The
reprojected path was run in-game and reported as looking good, on a chain with
no window override, so no real upscale was in play. Two things were asked
about specifically and not separately confirmed: whether HUD and subtitle text
stays crisp through a camera turn, and whether static geometry is free of
sub-pixel wobble when standing still. Both are covered by GPU tests — a HUD
pixel is asserted bit-identical to the current frame, and a static camera's
history fetch is asserted to land bit-exactly on the pixel's own centre — but
neither has been checked by eye against a real scene.

Frames that do not supply everything the reprojected path needs — depth, this
frame's and the previous frame's projection, both cameras and the pre-HUD
capture — fall back to the older motion-vector-free blend, where
`shimmerSuppression` applies and `taaBlend` is only a ceiling: that path cuts
a pixel's history weight the larger its raw frame-to-frame difference is, so a
cut or a snap-turn converges in about one frame rather than trailing for
several.

List `taa` **before** `bilinear`/`nvscaler`/`fsr`. Its reprojected path reads
the game's depth buffer, which only exists at the game's own render resolution,
so listed after one of those while it is doing a real upscale (windowWidth/
windowHeight larger than the game's mode) the reprojected path is unavailable
and the motion-vector-free fallback runs instead, with a line in the log saying
so. `taa` is the only depth stage that degrades rather than being skipped —
`ssao`/`ssr`/`motionblur`/`dof`/`fog`/`depthvignette` have nothing to run
without depth and are dropped outright.

**Cost.** Enabling `taa` adds a full-resolution copy of the back buffer every
frame, taken before the game draws its HUD, plus one permanently allocated
full-res RGBA16F texture to hold it. That is how the reprojected path knows
which pixels are overlay and must be passed through untouched. `motionblur`
needs the same capture and the two **share** it, so listing both costs no more
than listing either alone.

Because history is resampled and re-filtered every frame, `taa` softens the
image a little. The conventional remedy is a mild sharpener listed **after**
it — `effect=..., taa, cas, ...`. Note this is the exact opposite of
`motionblur`, where a following sharpener undoes the effect.

### Choosing a sharpener: sharpen vs FSR vs CAS

Three stages sharpen. Stacking them just double-sharpens, so pick one:

| Stage | Cost | Character |
| --- | --- | --- |
| `sharpen` | Heaviest | NVIDIA Image Scaling's NVSharpen — a full USM-style filter with its own coefficient tables and a large neighborhood |
| `fsr` | Medium | RCAS is limiter-driven: it refuses to sharpen anywhere doing so would clip. Very safe, but it declines to touch already-saturated edges at all |
| `cas` | Lightest | One 3x3 neighborhood and a simple cross filter. Sharpens more uniformly across the image than RCAS, and costs less than NVSharpen |

Note that `fsr` both reconstructs and sharpens, so listing it alongside
`sharpen` or `cas` double-sharpens too.

### Noise reduction: `nr`

An edge-aware (bilateral) spatial denoiser — it treats nearby pixels with a
similar brightness as "the same surface" and smooths between them, while
mostly leaving real edges alone. Useful on grainy/noisy rendering (software
dithering, low-precision shading, upscaled or emulator output) that a plain
blur would just as happily smear across genuine detail.

| Parameter | What it does |
| --- | --- |
| `nrIntensity` | How large a brightness difference still counts as "the same surface". Low = subtle, high = aggressive |
| `nrPasses` | How many times the filter runs in sequence (1–4) — compounds the smoothing independently of `nrIntensity` |
| `nrColorStrength` | How much of the filtered *color* to keep. Most real denoisers hit color harder than brightness by default, since color noise reads as far uglier at the same magnitude |
| `nrTonePreservation` | Protects *brightness/detail* specifically — 1.0 leaves luma untouched regardless of the other settings, denoising color only |
| `nrGrainPreservation` | Re-adds back some of the real detail the filter removed, so NR can smooth without flattening a deliberately grainy look |

### Ambient occlusion: `ssao`

Darkens creases, corners and the places where objects meet, by estimating how much of each
pixel's surrounding hemisphere is blocked by nearby geometry. id Tech 2-era renderers bake all
their lighting into lightmaps and have no ambient occlusion term whatsoever, so this is the
stage that makes objects look *seated* in the world instead of pasted onto it.

It is the only stage that needs more than the finished frame: it reads the game's depth buffer,
and it reads the game's projection by intercepting the `glFrustum` call the engine makes when it
sets up the 3D view. (Reading the projection matrix at swap time would not work — these engines
draw the HUD last under an orthographic projection, so by then the world's projection is gone.)
If either is unavailable — no depth buffer on the context, or the game builds its projection some
other way and never calls `glFrustum` — the stage no-ops instead of guessing, and the rest of the
pipeline is unaffected. On first successful capture it logs `projection: captured first frustum`,
which is the quickest way to confirm it is actually running.

| Parameter | What it does |
| --- | --- |
| `ssaoRadius` | How far from a pixel geometry still counts as occluding it, **in the game's own world units** — not a 0..1 fraction like nearly every other value here. Quake II units are roughly an inch, so useful values are in the tens. This is the one setting that genuinely needs tuning per game |
| `ssaoIntensity` | How dark fully-occluded pixels get. `0` is an exact no-op |
| `ssaoBias` | View-space epsilon that stops a flat surface occluding itself through depth-precision noise. Raise it if flat walls look dirty or banded; lower it if contact shadows have gone missing |

Put `ssao` **early** in the chain, ahead of `acestonemap` and `lutgrading`: it is a lighting
term, so it belongs on scene colors that are then graded, not painted over a finished grade.

Two caveats worth knowing before you tune it. Normals are reconstructed from the depth buffer
rather than read from a G-buffer the wrapper doesn't have, so they are unreliable on very thin
geometry and at silhouette edges. And 2D/HUD elements typically don't write depth, so they carry
whatever the world left behind them — meaning the HUD can pick up occlusion from geometry it is
drawn over. How visible that is depends entirely on the game's HUD.

### Depth of field: `dof`

Blurs whatever is not at the focus distance, using the game's own depth buffer. Unlike every
stage above it, and like `ssao`, this needs the game's projection as well as its depth — its
distances are in the game's own world units, and raw hardware depth cannot be converted into
those without the frustum. It no-ops rather than guessing when either is missing.

| Setting | What it does |
| --- | --- |
| `dofFocusDistance` | The distance that stays perfectly sharp, in world units. **`0` means auto** — focus on whatever is at the centre of the screen, so focus follows the player instead of staying pinned to the distance one room happened to need |
| `dofFocusRange` | Width of the fully sharp band around the focus distance, in world units, and also the distance over which blur ramps to full beyond it. Small is shallow and cinematic; large keeps most of the scene sharp |
| `dofBlurStrength` | `0`..`1`, scaling the maximum blur radius. `0` is an exact no-op, and is the default — depth of field is a strong stylistic choice, not a correction |

Put `dof` **early** in the chain, before `acestonemap` and `lutgrading`, for the same reason
`ssao` goes early: blurring a finished grade smears the grade rather than the scene.

Two limitations worth knowing. A blurred foreground will not correctly spill over a sharp
background — the blur is a gather, not a scatter, so it can soften an out-of-focus object but
cannot make it bleed past its own silhouette. And auto-focus snaps rather than glides: it reads
the centre depth fresh every frame, so walking past a doorway changes focus instantly where a
real lens would drift. Both are fixable, neither is free, and neither is worth it until the
basic effect is tuned to taste. Also note that HUD elements typically do not write depth, so
they inherit whatever the world left behind them and can blur along with it — the same caveat
`ssao` carries.

### Distance fog: `fog`

Fades distance toward a colour, using the game's own depth buffer and projection. Distances are
in world units, like `ssaoRadius` and `dof`'s.

This is not `depthvignette`. That fades distance toward **black**; this fades it toward a
**colour**, which is what real atmospheric haze does — it lightens and tints distance rather than
darkening it. The engine's own fog is per-vertex on geometry that can be very coarse, so it bands
across large surfaces; this is computed per pixel from real depth.

| Setting | What it does |
| --- | --- |
| `fogStart` | World units at which fog begins. Nothing at or nearer than this is touched at all |
| `fogEnd` | World units at which fog is full. Linear in between, matching the `GL_LINEAR` fog model these engines used |
| `fogIntensity` | `0`..`1`, scaling the whole ramp. `0` is an exact no-op and is the default |
| `fogColorR/G/B` | `0`..`1` each. Default is a desaturated blue-grey; warm it up for rusty exteriors, cool it for interiors |

Put `fog` **early** in the chain, before `acestonemap` and `lutgrading` — fog is part of the
scene, so it wants grading along with everything else rather than being painted over a finished
grade.

The same HUD caveat as `ssao` and `dof` applies: 2D elements that do not write depth inherit
whatever the world left behind them, so a HUD can fog along with the geometry it covers.

### Light shafts: `lightshafts`

Volumetric god rays: each pixel marches toward the light and accumulates what it passes through,
so bright sources streak and geometry carves shadows out of the streaks.

Unlike every other depth-era stage, this needs **neither depth nor a projection** — which also
makes it the one that still works on a frame captured before the game established a 3D view.

The interesting part is that a proxy has no way to be *told* where the light is, and a fixed
screen position would be useless as soon as the camera moves. So the light is **found in the
frame**: a first compute pass takes the brightness-weighted centroid of everything above
`shaftsThreshold`, and a second radiates from there. A weighted centroid rather than the single
brightest pixel, because one bright texel is noise-sensitive and would make the rays swim between
frames.

| Setting | What it does |
| --- | --- |
| `shaftsIntensity` | `0`..`1`, how much shaft light is added. `0` is an exact no-op and is the default |
| `shaftsDensity` | `0`..`1`, how far toward the light each pixel marches as a fraction of its distance. A pixel further away than the march reaches picks up nothing |
| `shaftsDecay` | `0`..`1`, per-step falloff — this is what tapers a ray. Near `1` for long shafts |
| `shaftsThreshold` | `0`..`1`, the luma that counts as light, for both finding the source and accumulating along the ray |

`shaftsThreshold` is the setting that matters. The detector cannot tell a lamp from a bright
wall, so a large pale surface can drag the centroid — and the rays — away from the actual light.
Raise it until only genuine highlights qualify.

The honest limitation: when the light is off-screen there is nothing in the frame to find, which
is exactly when a real engine would still draw shafts. That is inherent to detecting from the
image rather than being told by the renderer, and no threshold fixes it.

### Screen-space reflections: `ssr`

Upward-facing surfaces pick up a mirrored image of whatever is already on screen above them:
floors catch the room, water catches the sky.

The trace itself is the easy part, and reuses `ssao`'s reconstruction exactly — raw depth
unprojects to a view-space position, neighbouring positions give a normal, the view vector
reflects about it, and the ray is marched 32 steps. Each step is projected back to a screen
coordinate; when the ray passes *behind* what the depth buffer says is there, it has hit, and
that pixel is the reflection.

The hard part is knowing **what should reflect at all**. A real engine reads a roughness or
material channel per pixel. A GL 1.1 game supplies nothing of the kind — there is no signal
anywhere in the frame that says "marble" rather than "carpet". So this stage guesses from
geometry: `ssrUpThreshold` is a minimum upward tilt, and only surfaces above it reflect, on the
reasoning that floors, water and polished tables are what a player expects a reflection in.
"Upward" means upward *in the world* — see `ssrWorldUpAxis` below.

Facing up is not enough on its own: the tops of heads, crates and every upward facet of a
low-poly model face up too. So a surface must also stay **flat for a good distance** —
positions 4, 12 and 24 pixels away in eight directions must lie on its own plane, or the
reflection fades out. Eight directions rather than four matters on floor gratings: with only
up/down/left/right, the crossing of two bars passed as floor while everything around it failed,
and every crossing became a bright speck. And a ray that ends behind a surface facing the same
way it travels did not reflect off it, it passed underneath. That is what the floor of a recess
does (the lower floor under a grating): its rays are treated as blocked, so they reflect nothing
instead of a random mix of bar and wall light. Pixels the game drew its HUD on are left alone,
and a ray landing on the HUD reflects nothing, so menus and banners are never mirrored into the
floor.

| Setting | What it does |
| --- | --- |
| `ssrIntensity` | `0`..`1`, how strongly a reflection is blended over the surface. `0` is an exact no-op and is the default |
| `ssrMaxDistance` | World units, how far a ray may travel. The step count is fixed, so raising this lengthens each step: more reach, less precision |
| `ssrThickness` | World units, how far behind a surface a ray may be and still count as hitting it. Too small is patchy, too large latches onto the background |
| `ssrUpThreshold` | `0`..`1`, the minimum upward tilt for a surface to reflect. `0` is everything facing up at all, `1` turns the stage off without unlisting it |

Three honest limitations, all consequences of that one guess:

- It is a guess about **orientation standing in for a fact about material**, so it is wrong in
  both directions: carpet reflects as readily as marble, and a mirror hung on a wall does not
  reflect at all.
- Only what is **already on screen** can be reflected. Geometry behind the camera or off the
  frame edge has no pixels to gather, which is why reflections fade toward the border rather than
  ending abruptly.

The first needs material information the game does not have, so it stays.

"Up" used to be a third limitation — it was measured in *view* space, so pitching the camera
swung the gate off true and levelling out restored it. It is now measured in **world** space,
using the camera matrix the proxy reconstructs from the game's own matrix calls. That needs one
thing the camera cannot supply, because it is an engine convention rather than anything a view
matrix reveals:

| Setting | What it does |
| --- | --- |
| `ssrWorldUpAxis` | `x`, `y` or `z` — which world axis points up in your game. `z` (the default) is right for Quake II-engine games including Anachronox; many other engines use `y` |

Get it wrong and the symptom is unmistakable: reflections appear on walls instead of floors. A
game whose view matrix is never captured at all keeps the old view-space behaviour rather than
losing its reflections.

### Camera motion blur: `motionblur`

Smears the frame along the camera's own movement between the previous frame and this one —
reprojecting each pixel's depth-derived world position through last frame's camera and measuring
how far it moved on screen.

It is **camera motion only, permanently** — not a limitation to be lifted later. This proxy
intercepts fixed-function draw calls, not per-object transforms, so an individual object's
velocity never exists anywhere in the interception surface to be read. An NPC walking across an
otherwise-still frame will not smear; turning or moving the camera will.

Like `ssao`/`dof`/`fog`/`ssr` it needs the game's depth buffer and projection, and it additionally
needs both this frame's and the previous frame's camera (see `ssrWorldUpAxis` above for how the
camera is reconstructed) and a copy of the frame from *before* the HUD is drawn, so HUD and
dialogue pixels can be told apart from world pixels and excluded from the blur rather than
smearing text into the scene behind it. Any one of those being unavailable no-ops the stage rather
than guessing.

| Setting | What it does |
| --- | --- |
| `motionBlurStrength` | `0`..`4`, a multiplier on the measured screen-space velocity. `0` is an exact no-op. **Default is `1.5`**, and the range is wider than every other intensity here on purpose: `1.0` means "smear over exactly one frame of camera motion", which at 60fps is ~16ms and reads as a shimmer rather than as blur. `2`-`3` is a heavy cinematic look. Also unlike the others it defaults non-zero, because `motionblur` isn't in the shipped `effect=` line - listing it is already the opt-in |
| `motionBlurMaxRadius` | `0`..`0.5`, a **fraction of the screen** (not a world unit like `ssaoRadius`) — the longest smear allowed. A scene cut or a teleport produces an enormous inter-frame camera delta that would otherwise smear the whole screen; this bounds that without needing cut detection |

Put `motionblur` **early** in the chain, before `bilinear`/`nvscaler`/`fsr`, for the same reason as
`ssao`/`dof`/`fog`/`ssr`: it reads the game's depth buffer, which only exists at the game's own
native render resolution, so listed after a real upscale it can only no-op (logged once).

**Do not list a sharpener after it.** `nvscaler`, `cas` and `sharpen` amplify local contrast,
which is exactly what a blur removes, so `..., motionblur, nvscaler, ...` comes out visibly weaker
than the same list without the sharpener. Nothing warns about it, because both stages are doing
precisely what they were told. Put sharpeners before `motionblur`, or drop them while tuning it.

**What a correct result looks like**, so it isn't mistaken for a broken one: turning smears the
whole frame; strafing past nearby geometry smears strongly; strafing across open space smears
weakly; walking straight forward barely smears near the centre of the screen. That last one is
real parallax rather than a fault - walk toward something and the point you are looking at hardly
moves on screen. An NPC crossing an otherwise still frame never smears at all, because the proxy
cannot see per-object motion.

If nothing appears to blur, set `cameraLogInterval=60` and check the log for
`motion_blur: frame N turned X deg ... wrote=yes`, which separates "the stage never ran" from
"the camera didn't move" from "something downstream undid it".

**Status: produces visible blur in Anachronox, partially validated.** The stage was confirmed to blur the
world there once a trailing `nvscaler` was removed from the chain. What has NOT been explicitly
checked is the HUD: the "first `glOrtho` means the world is finished" assumption that separates
world pixels from HUD pixels (see `world_capture.h`) was not reported on either way — see
`docs/enhancement-opportunities.md` for what that validation involves and what to look for
(sharp HUD, smeared world) once it has been run.

### Local contrast: `localcontrast`

The "clarity"/"texture" pair familiar from photo editors: boosts brightness
detail by unsharp-masking against two different blur radii, so the two
controls act at genuinely different, independent spatial scales.

| Parameter | What it does |
| --- | --- |
| `localStructureStrength` | Boosts fine detail/micro-texture (small blur radius) |
| `localToneStrength` | Boosts broad midtone separation — the classic "clarity" look (large blur radius) |

Both default to a modest `0.3`; `0` for either disables that layer.

### Gamma and brightness: `gamma`

The "everything is too dark on my monitor" control. Per pixel, in this order:

```
c = max(color.rgb * brightness, 0)
c = pow(c, vec3(1 / gamma))
```

`brightness` is applied first, and as a **gain** rather than an offset. That is
what makes this a real gamma curve instead of an additive lift: black is `0`,
`0 * anything` is still `0`, so the floor stays put at every setting. An
additive brightness control raises black off the floor, and the image goes grey
and washed out long before it looks brighter.

| Parameter | What it does |
| --- | --- |
| `gamma` | Display exponent, `0.5`–`3.0`. `1.0` is an exact no-op, above `1.0` brightens the midtones, below `1.0` darkens them. `2.2` is the classic correction. The low end stops at `0.5` because the shader divides by this value |
| `brightness` | Linear gain applied before the exponent, `0.0`–`2.0`. `1.0` is a no-op |

Both default to `1.0`, so listing `gamma` in `effect=` and leaving the values
alone costs one dispatch and changes nothing.

Note that this acts on the **composited frame**, unlike a game's own
brightness/gamma cvars, which typically rebuild palettes or relight lightmaps —
so it reaches content those never touch, and the two stack if you use both.

### Example configurations

**Sharper image, minimal stylization** — a good first thing to try:

```ini
effect=smaa, cas, dither
sharpness=0.6
ditherStrength=0.7
```

**Preview a lower-res look with FSR 1** (no performance change - see below):

```ini
effect=fsr, dither
scale=0.75
sharpness=0.75
fsrDenoise=1
```

This resamples-then-reconstructs a frame the game already rendered at full
resolution, so it's a way to preview what a given `scale` would look like, not
an actual performance/quality tradeoff - the game still does the same amount
of rendering work either way.

**Real upscaling** — the game renders smaller, this proxy reconstructs it up
to fill a bigger window:

```ini
effect=fsr, dither
windowWidth=800
windowHeight=600
sharpness=0.75
fsrDenoise=1
```

Set the game's own video mode to the SMALLER resolution (e.g. Anachronox's
400x300 preset) separately, in-game - `windowWidth`/`windowHeight` above then
forces the actual window bigger, and an upscale-capable stage (`bilinear`,
`nvscaler` or `fsr`) automatically reconstructs the smaller rendered frame up
to fill it; `scale` above is ignored in favor of the real, detected ratio.
Keep windowWidth/windowHeight at the same aspect ratio as the game's chosen
resolution (an exact multiple, as 800x600 is of 400x300) or the image comes
out stretched on one axis. This also works with `effect=none` (just a plain
stretch, no reconstruction quality) - list an upscale stage for a real one.
`ssao`/`depthvignette` only see the game's own native-resolution depth
buffer, so list them BEFORE the upscale stage if you use both.

**Supersampling (the opposite direction)** - the game renders BIGGER than the
window and this proxy resolves it down on present, which is true antialiasing
rather than reconstruction:

```ini
renderWidth=1280
renderHeight=960
```

Set these ABOVE the resolution the game itself renders at (its own video mode),
not above your monitor; a value below the game's own viewport is refused,
because rendering smaller is a different feature wearing this one's name. Both
must be set - either alone is ignored, the same both-or-nothing rule
`windowWidth`/`windowHeight` uses. `renderFloatBuffer=1` additionally makes that
offscreen buffer RGBA16F, so the game's own blending accumulates at 16-bit float.

Supersampling supersedes the upscalers: with it active, `fsr`/`nvscaler`/
`bilinear` have nothing left to reconstruct and fall back to their same-size
behaviour, which the log says once so it does not look like a malfunction. The
cost is real - 2x on each axis means every stage in `effect=` does four times
the work, and the game takes noticeably longer to load because its loading
screen renders frames too.

The downsample on present is a true box average at any ratio, not just at 2x:
it halves the image exactly as many times as it can before the final blit, and
each exact halving averages a full 2x2 of source pixels. Ratios above 2x are
therefore worth what they cost. (Before this was fixed the resolve was a single
bilinear tap, which reads 4 source pixels no matter how many were rendered - at
4x that is 4 of every 16, so most of the extra fill rate bought nothing.)

Two limitations worth knowing before turning it on: depth runs at 24-bit
precision rather than the game's usual 32, and there is **no stencil
attachment** - in a game that uses stencil, shadow and mirror masks will be
wrong while this is on. `opengl32_enhancer.ini` has the details of both.

Two limitations are accepted rather than fixed, and both are real:

**Pixel-unit GL state is not scaled.** "The game believes nothing has changed"
holds for the viewport and the scissor rectangle and does not hold for anything
measured in pixels. `glPointSize` and `glLineWidth` are forwarded exactly as the
game sets them, so at 2x an id Tech 2 `R_DrawParticles` draws particles at half
their intended size relative to the frame around them, and the same applies to
wireframe and debug line widths. The engine's own screenshot command is affected
for the same reason - it reads back the number of pixels it believes the frame
is, and so captures a corner of a frame that is now larger than that. Use the
`frameDumpKey` dump instead, which is sized from the real render target.

**Depth runs at lower precision.** The offscreen buffer's depth attachment is
`DEPTH_COMPONENT24`, while the pixel format the game itself chose is typically
32-bit depth, so depth testing is less precise with this on than with it off and
a scene already close to z-fighting can start doing it. It has to stay 24:
`glBlitFramebuffer` requires matching depth formats on both sides, and the
depth texture the depth-consuming stages read is 24. The trade is more colour
samples for less depth precision; flickering along coplanar surfaces that
appears only with this on is this, and turning it off is the fix.

**Status: in daily use in Anachronox.** The shipped ini renders at 2560x1600
over the game's 640x480, and that is what [widescreen](#display-widescreen-black-bars-and-fullscreen)
is built on. Frames were checked by eye on six maps at 60 fps. The history
below is from the first run.

A 1280x960 render
over a 640x480 game was run with the full twelve-stage chain: the target
allocates, the world pass runs, sixteen auto-mipmap chains generate, and there
are no GL errors in steady state. One frame goes wrong when the game creates
its second GL context, and that frame has since been fixed: the latch taken in
the old context no longer survives into the new one, so the frame after a
context change renders unscaled into the new context's back buffer instead of
scaling its viewports against a framebuffer that no longer exists. What that
run saw as "a dropped frame" was the resulting `GL_INVALID_OPERATION`.

At the time, whether the image looked right was not checked by eye; it has been
since, as above. The resolve is also
covered by GPU assertions - at 4x, a periodic pattern is asserted to come back
carrying the average of the whole 4x4 box rather than the two pixels a single
bilinear tap reads, and the presented frame is asserted to fill the window
rather than a corner - but neither stands in for looking at a real scene.

**sRGB correctness** - run the whole post chain on linear light instead of
sRGB-encoded values:

```ini
srgbCorrect=1
```

sRGB is roughly a 2.2-power encoding, so averaging two encoded values is not
the encoding of their average - it comes out darker. Every stage that
averages, blurs, thresholds or tone-maps (`bloom`, `acestonemap`,
`lightshafts`, `nr`, `localcontrast`, `dof`, `motionblur`, `taa`, `smaa`, and
the supersample resolve itself) has been weighting the encoding instead of the
light. The supersample resolve makes the error concrete: black against white
resolves to **127** averaging encoded values, the behaviour without this on,
and **188** averaging light - both measured by the test suite. With
`srgbCorrect=1` the chain decodes once after capture, runs entirely in linear
light, and encodes once on present; three stages that want display-referred
values instead - `lutgrading`, `dither`, `gamma` - get a conversion inserted
around them, and the halving steps of the resolve are fed linear regardless
of what the chain ends in.

**The resolve is only fully linear at exact power-of-two ratios.** The encode
runs after the halving steps but before the final remainder blit, so a 2x,
4x or 8x supersample resolves entirely in linear light, but a 3x resolve runs
one halving in linear and shrinks the residual 1.5x on already-encoded
values, and below 2x supersampling there are no halvings at all - the whole
downsample is that one remainder blit, on encoded values, and `srgbCorrect`
changes nothing about the resolve at that ratio. This is a known follow-up,
not fixed here.

Vendor-supplied stages are a separate gap this switch does not cover:
`smaa`, `fsr`, `nvscaler` and `cas` each hard-code an internal threshold
calibrated against gamma-space input (`smaa`'s edge-detection threshold is
the clearest example), with no config knob to retune it. "Expect to re-tune
your values" below does not apply to them - there is nothing exposed to turn.

Off by default, and not a drop-in improvement: every tuned value in a working
`effect=` line - `bloomThreshold`, `acesStrength`, LUT strength, dither
strength, all of it - was tuned by eye against the gamma-space chain this
project has always run, and turning this on changes what every one of those
numbers means. Expect to re-tune, not just flip the switch. It also costs two
extra full-screen passes per frame.

**This does not make the game's own rendering linear.** The game still
uploads gamma-encoded textures and blends them in gamma space with its own
fixed-function pipeline; this corrects the post chain only, from the captured
frame onward. Making the game's own blending linear would need sRGB texture
views plus `GL_FRAMEBUFFER_SRGB` on a framebuffer the game believes is
ordinary, which double-corrects everything the game composites itself -
including the HUD - and is a different, much riskier feature.

**Status: NOT YET VALIDATED IN-GAME.** This has not been run in Anachronox, or
any game - no config-summary check, no GL-error check, nothing by eye. Every
claim above comes from the test suite only: the exact piecewise sRGB transfer
function (`0.5` decodes to `0.21404`, not the `0.21764` a `pow(2.2)`
approximation gives), the per-stage colour-space table, and the 127-vs-188
resolve case. A linear chain running against art authored and tuned for the
gamma-space look is exactly the kind of change that needs a human's eye before
it can be trusted, and that check remains outstanding - the same gap
supersampling and real TAA are still carrying.

**Clean up noisy/grainy source, then add some punch:**

```ini
effect=nr, localcontrast, dither
nrIntensity=0.6
nrPasses=2
nrColorStrength=1.0
nrTonePreservation=0.2
localStructureStrength=0.4
localToneStrength=0.4
ditherStrength=0.7
```

**Full cinematic look** — reconstruction, glow, tone mapping, grading and lens
simulation:

```ini
effect=taa, bilinear, fsr, bloom, acestonemap, lutgrading, vignette, chromaticaberration, dither
scale=1.0
bloomThreshold=0.8
bloomIntensity=0.5
acesStrength=0.8
lutPath=cyberpunk.cube
lutStrength=0.3
vignetteIntensity=0.25
vignetteRadius=0.7
chromaticAberrationStrength=0.3
taaBlend=0.85
taaJitter=true
sharpness=0.75
ditherStrength=0.7
```

**Everything off** (useful when checking whether the proxy itself is the cause
of a problem):

```ini
effect=none
textureEffect=none
```

## Display: widescreen, black bars and fullscreen

Games from this era assume a 4:3 monitor. Shown on a 16:10 or 16:9 screen they
come out stretched wide, and their fullscreen modes switch the monitor to an old
4:3 resolution it then stretches itself. Four settings fix that. They are
separate from `effect=`, and work with `effect=none` too.

| Setting | Default | What it does |
| --- | --- | --- |
| `widescreen` | `1` | Real widescreen for a game that only renders 4:3. The 3D view is widened to the window's shape (Hor+: more scene at the sides, the same vertical view, nothing stretched), while the HUD, menus and any small 3D view stay at their own 4:3 shape in the centre. Needs supersampling (`renderWidth`/`renderHeight`) |
| `keepAspect` | `1` | Shows the game at its own aspect ratio with black bars filling the rest of the window, instead of stretching it. With `widescreen` on there is nothing left to fill, so this only matters with `widescreen=0` |
| `borderlessFullscreen` | `1` | In fullscreen, keeps the desktop resolution and covers the monitor with the game's window, instead of switching the monitor to the game's old 4:3 mode |
| `windowWidth`/`windowHeight` | `0` (game decides) | Forces the window's size, e.g. a resolution the game's own menu doesn't offer. Both must be set |

**How widescreen works.** The game keeps rendering at its own 4:3 resolution,
into a supersampled target as wide as the window. `glViewport`/`glScissor`
calls covering the whole frame are mapped to the whole target, and any smaller
rectangle to a centred 4:3 area. The game's `glFrustum` is widened horizontally
by the window's aspect divided by the game's (1.2 for 16:10, 1.33 for 16:9), and
its 2D `glOrtho` is widened about its centre, so the HUD lands in the middle at
its own shape. Plain-colour 2D fills meant to cover the whole screen (fades,
cinematic letterbox bars, black backdrops) are stretched to the full width, so
the sides don't stay visible through them. Full-screen pictures keep their 4:3
shape.

The target's width follows the window's actual shape: `renderHeight` sets the
quality, and the width becomes `renderHeight` x the window's aspect (2560x1600
in a 16:10 window, 2844x1600 in a 16:9 one). It follows resizes and works in
fullscreen on any monitor. When the window already has the game's shape, nothing
is widened.

**The limit, plainly: the game still decides what to draw from its own 4:3
view.** Something just beyond the old view's edge can be missing at the far
sides, or appear a moment late as it comes into view. In Quake II-engine games,
launching with `+set r_nocull 1` stops this for the world. Characters and other
models are culled by the game regardless.

The shipped ini is set up for this: 2560x1600 window and render target,
widescreen on.

```ini
windowWidth=2560
windowHeight=1600
renderWidth=2560
renderHeight=1600
widescreen=1
```

Set `windowWidth`/`windowHeight` to your monitor's resolution or less, and
`renderHeight` to the vertical resolution you want the game rendered at.

**Status: confirmed in Anachronox.** Widescreen was checked on six maps, the
main menu and the options screen at 2560x1600 (16:10) and 2560x1440 (16:9):
correct proportions, at 60 fps. Black-bar mode was checked on the intro and the
main menu. Not yet checked: dialogue, the battle screen, and a fade caught
halfway through.

## Texture effects

Separately from the `effect=` pipeline — which only ever touches the final
composited frame — the `textureEffect=` setting runs the game's *own textures*
through a single stage as they are uploaded, in place.

Only small, uncompressed `GL_RGBA`/`GL_UNSIGNED_BYTE` uploads are handled
(there is no S3TC/BC decoding), and dimensions are never changed — only pixel
content is.

| Value | Behavior |
| --- | --- |
| `none` | No texture-level processing. **Default.** |
| `sharpen` | The same NVIDIA Image Scaling adaptive-sharpen pass as the `sharpen` stage, at the `sharpness` value |
| `cas` | The `cas` stage's Contrast Adaptive Sharpening, also at `sharpness`. Lighter than `sharpen`, which matters here because this runs on every eligible texture at load time |
| `invert` | Debug/demo — handy for spotting which draws use which textures |

All of them pass the source alpha channel through untouched. That matters far
more here than in the `effect=` pipeline: the back buffer is opaque, but a
game's textures use alpha as a cutout/blend mask. A stage writing a constant
alpha would turn every alpha-masked sprite, font glyph and decal into an
opaque rectangle — on screen, it looks like the texture has gained a
solid-color background. Alpha is deliberately not sharpened either, since that
would harden cutout edges the game blends on purpose.

`fsr`, `nr` and `localcontrast` are all deliberately rejected here — every one
of them is multi-pass with its own owned intermediate texture(s) sized to the
upload, so all three would reallocate on nearly every texture at many
different sizes (`fsr`'s EASU pass is also a near no-op at identical
dimensions anyway). Use `cas` for texture-level sharpening; `nr` and
`localcontrast` are whole-frame/whole-scene effects, not really about a single
asset's own texel data in the first place.

Older config files may still say `textureSharpen=1`/`0`; it is read as an
alias for `textureEffect=sharpen`/`none`.

## Anisotropic filtering

`anisotropy` (0..16, default 8 in the shipped ini) fixes the classic id Tech
2-era "blurry floor a few feet ahead" look. Anisotropic filtering didn't
widely exist when these renderers were written, so their world/model textures
only ever request `GL_LINEAR_MIPMAP_NEAREST` ("bilinear mip," not true
trilinear) and never anisotropic filtering at all.

This is a separate mechanism from `effect=`/`textureEffect=` — it intercepts
`glTexParameter*` calls rather than the composited frame or a texture upload.
Whenever the **game itself** sets a mipmap-capable `GL_TEXTURE_MIN_FILTER` on
a 2D texture, that's the engine's own per-texture signal "this one uses
mip-mapping" — it gets upgraded to full trilinear plus the configured level of
anisotropic filtering (capped to whatever the GPU/driver actually supports).
2D/UI/HUD/font elements are conventionally uploaded with a *non*-mipmap min
filter specifically so they stay pixel-exact, and those are left completely
untouched — texture size and upload order aren't reliable ways to tell the
two apart, but this signal is.

`0` disables the feature entirely (every `glTexParameter*` call forwarded
exactly as the game made it). There's essentially no reason to use less than
the hardware maximum (usually 16): the visual cost of *not* using anisotropic
filtering is far more noticeable than its performance cost on anything made
in the last decade-plus.

## Screenshots and performance stats

**Screenshots.** Set `screenshotKey` to a virtual-key code (e.g. `0x7A` for
F11) and press it in-game to save the finished frame, every effect applied,
as `opengl32_enhancer_shot_000.bmp`, `_001.bmp`, ... next to the game's `.exe`.
It is read straight off the back buffer before the frame is shown, at the
window's full size, so it never disturbs the window. (Capturing a GL window
from outside, e.g. with `PrintWindow`, can make it flicker grey.) `0`, the
default, turns it off. For the unprocessed frame plus depth, to tune with, use
`frameDumpKey` instead (see
[Tuning against a real game frame](#tuning-against-a-real-game-frame)).

**Performance stats.** `debugStats=1` reports where the frame time goes every
two seconds, in `opengl32_enhancer.log` and in the game's window title:

- fps;
- CPU time: the game's own, the effects', and how long `SwapBuffers` waited
  (a big wait means the GPU is the bottleneck);
- GPU milliseconds for each `effect=` stage;
- draw calls and texture uploads.

Use it to find which stage to drop or tune. With vsync on, fps sits at the
refresh rate whenever the frame fits, so compare GPU milliseconds rather than
fps. For reference, the full shipped chain of 16 stages runs at 6–9 ms of GPU
time per frame at 2560x1600 in Anachronox.

## Tuning settings: the config editor

Getting `effect=` and its parameters right by editing the ini, relaunching the game, loading a
save and walking to somewhere representative is a slow loop. `config_editor.exe` collapses it:
it renders a scene, runs **the real `ApplySelectedEffect()` pipeline** over it — the same code
the DLL runs in-game, not a preview that approximates it — and puts an ImGui panel beside the
result. Stages can be toggled, reordered and retuned live, then saved back to the ini.

It is a separate application rather than an in-game overlay on purpose. An overlay would mean
subclassing the game's window procedure from inside its process and fighting it for mouse and
keyboard input — a lot of risk, in someone else's address space, to move a slider. The editor
owns its own window, message loop and GL context, so none of that applies.

It ships prebuilt in the build artifact and the release archive, next to
`opengl32.dll` — so if you followed the quick start it is already sitting in the game's
folder, and running it there edits that game's ini directly, with no arguments and no setup.

To build it from source instead:

```sh
cmake --build --preset x86-release --target config_editor
build-x86-release/config_editor_dir/config_editor.exe [path/to/opengl32_enhancer.ini]
```

With no argument it edits the copy of the ini sitting next to it; pass a path (the game's own
ini, say) to edit that instead. **Save writes values in place** — the surrounding comments,
which are the actual reference for what every setting does, are preserved rather than
regenerated away.

### Tuning against a real game frame

The editor's built-in scene is a synthetic room built at Quake II's scale, which is enough for
most settings. But the ones that are hardest to get right are exactly the ones it cannot model
honestly: `ssaoRadius` is denominated in the game's own world units, and `bloomThreshold`
depends on the actual brightness distribution of the game's art.

So the DLL can hand the editor a real frame. In-game, press `frameDumpKey` (F12 by default) to
write the current frame — color, depth and the captured projection — next to the game's `.exe`.
Load that file in the editor and every stage, `ssao` and `dof` included, runs against genuine game content
with genuine depth. The dump is taken before any stage runs, so it works with `effect=none` too
and always yields unprocessed source.

**Show depth map** displays the dump's depth plane itself instead of the post-processed result.
Depth otherwise only ever reaches the screen indirectly, through `ssao` and `depthVignette`, so
this is the one way to check the input those stages are actually getting before blaming their
settings. The view normalizes across the frame's own depth span, which is what makes it readable:
raw hardware depth is hyperbolic, so a real frame covering 51–1192 world units can occupy under
8% of the 0–1 depth range and look like a flat rectangle drawn as-is. Alongside it the editor
reports that span in the game's world units — the unit `ssaoRadius` is denominated in — and says
so loudly if the depth is flat, which means the dump was taken somewhere with no 3D view and
nothing depth-based can be tuned against it.

### Rendering frames from the command line

For A/B comparisons there is also a headless mode, with no window and no clicking:

```sh
config_editor.exe <ini> --render <dump> <out.bmp> [frames]
```

It renders the frame dump through the real pipeline with that ini's settings and writes the
result as a BMP at the dump's own resolution. `frames` (default 8) is how many frames to run
first, so `taa`'s history settles. Run it from the game's folder, since `lutPath` is relative.
Rendering the same dump with two inis gives two images made from identical input, which is the
fairest way to compare settings without restarting the game.

## How it works

1. Windows resolves `opengl32.dll` next to the game's `.exe` before the copy
   in `system32`, so the game loads this proxy instead of the real library.
   (`opengl32.dll` is not on the KnownDLLs list, which is what makes this
   possible.)
2. The proxy locates the genuine system OpenGL library via
   `GetSystemDirectoryA` and forwards every exported call to it, so the game
   behaves exactly as before.
3. `wglSwapBuffers` is intercepted. Before the real one is called, the
   finished frame is captured into a texture and run through the configured
   chain of GL 4.3 compute shaders, then blitted back.
4. `glTexImage2D` is intercepted separately for the optional
   [texture effects](#texture-effects), and `glTexParameteri`/`glTexParameterf`
   for [anisotropic filtering](#anisotropic-filtering).
5. The matrix calls — `glFrustum`, `glOrtho`, `glMatrixMode`,
   `glPushMatrix`/`glPopMatrix` and the calls that modify the current matrix —
   are watched to work out where the camera is and which way it points.
   `ssr`, `taa` and `motionblur` need that to relate a pixel to a point in the
   world.
6. With supersampling, `glViewport`/`glScissor` are rescaled into the larger
   target. With [widescreen](#display-widescreen-black-bars-and-fullscreen),
   `glFrustum`/`glOrtho` are widened too, and the `glBegin`/`glVertex2*`/`glEnd`
   of full-screen 2D fills are stretched to the full width. These are the only
   calls whose arguments the proxy changes.

Exports are emitted under their true undecorated names through a `.def` file,
since `__declspec(dllexport)` alone would apply `__stdcall`'s `@N` decoration
on x86 and no longer match what a host application imports by name.

## Troubleshooting

**Nothing happens — the game looks unchanged.** Check that `effect=` is not
commented out (a leading `;` comments a line) and does not read `none`. Check
too that the game really is OpenGL; many games ship both a Direct3D and an
OpenGL renderer and default to Direct3D.

**The game will not start, or exits immediately.** The most likely cause is a
bitness mismatch: this is a 32-bit DLL, and a 64-bit game cannot load it.

**Strange artifacts, or the screen is black.** Check whether another
`opengl32.dll` wrapper is already installed in the game folder. Software
renderers and debug wrappers — Mesa/Gallium, GLIntercept, ANGLE, WARP — also
install themselves as `opengl32.dll`, and only one can win. A clean game
install with only this DLL added is the fastest way to rule that out.

**Quake II-engine games (including Anachronox) ignore the DLL.** These load
their renderer through the `gl_driver` cvar rather than linking `opengl32.dll`
directly. Set `gl_driver` to the proxy, or leave it at its default of
`opengl32` and make sure the proxy is the `opengl32.dll` in the game folder.

**The game is stretched, or doesn't fill the screen.** Widescreen needs
supersampling: check that `renderWidth` and `renderHeight` are both set. With
`widescreen=0`, `keepAspect=1` gives black bars at the sides; `keepAspect=0`
stretches. The log line starting `render_target:` says which mode is active and
by how much the view is widened.

**Things pop in at the far sides in widescreen.** The game decides what to draw
from its own 4:3 view, so it can skip something only the widened sides show. In
Quake II-engine games, `+set r_nocull 1` on the command line fixes this for the
world; characters and other models are culled by the game regardless.

**Effects are disabled with a message about GL 4.3.** The GPU or driver does
not expose the compute-shader support the effects need. This is expected on
very old hardware, and on software renderers.

**Checking the camera capture.** This proxy works out where the camera is by
watching the game's matrix calls — a heuristic about how the engine draws, not
something the game tells it, and `ssr`, `taa` and `motionblur` depend on it. To check
it works in your game, set `cameraLogInterval=60` in the ini, play for a few
seconds, and read `opengl32_enhancer.log`: the logged position should slide as
you walk and hold still as you turn. If it jumps around while you stand still,
the capture is picking up something that is not the camera.

## Building from source

Windows and MSVC only, targeting x86 (32-bit) — `wglSwapBuffers` interception
targets 32-bit OpenGL games, which is what nearly all of them are.

```sh
cmake --preset x86-release
cmake --build --preset x86-release --target opengl32_enh32
```

The resulting `build-x86-release/opengl32_enh32.dll` is what gets renamed to
`opengl32.dll` for installation.

`.github/workflows/build.yml` performs a from-scratch build with no local
Visual Studio assumptions, and produces the same three-file install archive as
a CI artifact.

## Running the tests

Most stages have a GPU-backed test (`*_test.cpp`) that creates a real GL
context and drives the effect's compute pipeline directly. `post_effects_test`
is an integration test: it runs the actual `opengl32_enhancer.ini` from this
repository end to end and writes before/after `.ppm` images for a human to
judge.

Every test target is registered with CTest, so the whole suite runs with:

```sh
cmake --build --preset x86-release
cd build-x86-release && ctest --output-on-failure
```

Prefer `ctest` over globbing `*_test.exe` in the build directory. A glob also
picks up stale executables left behind by targets that have since been
removed — which makes a deleted test look like a failing one — and it runs
each test from whatever the current directory happens to be, whereas CTest
runs each from its own build directory, where the fixtures it expects (the
copied `opengl32_enhancer.ini` and `cyberpunk.cube`) actually live.

The tests create their own windows and run unattended, but they do need a real
GPU and driver: they cannot pass on a machine without working GL 4.3 compute
support.

## Credits

Several stages are hand-ported to GLSL 430 compute shaders from public
reference implementations:

- **FSR 1** (`fsr`) and **CAS** (`cas`) — from AMD's
  [FidelityFX](https://github.com/GPUOpen-Effects/FidelityFX-CAS) reference
  (`ffx_fsr1.h`, `ffx_cas.h`).
- **NVScaler / NVSharpen** (`nvscaler`, `sharpen`) — from
  [NVIDIA Image Scaling](https://github.com/NVIDIAGameWorks/NVIDIAImageScaling).
- **SMAA** (`smaa`) — from the
  [reference SMAA implementation](https://github.com/iryoku/smaa).

[Dear ImGui](https://github.com/ocornut/imgui) (v1.91.5, MIT) is vendored under
`third_party/imgui` and used only by `config_editor.exe` — the shipped `opengl32.dll` does not
link it.

Each ported source file carries the original copyright and license notice in
its header, along with notes on every deliberate deviation from the reference.

## License

[MIT](LICENSE). The third-party ports listed above are MIT licensed too, so
they are compatible; their original notices are reproduced in the
[LICENSE](LICENSE) file and must be retained in any redistribution.
