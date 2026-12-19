# Local patches: `hdr-effects` branch

This branch is mango `wl-only` (0.19.16, `acc40ea6`; rebased 2026-12-16) plus:

- HDR on the Vulkan renderer **together with** blur, rounded corners and shadows,
  by vendoring Scroll's wlroots, which has these effects built in. scenefx is
  not used.
- A live `sdr_nits` (and `sdr_gamut`) control.

The branch is pushed to the `fork` remote (francomeisterm/mango). The binaries are installed to `~/.local/bin/mango` and
`~/.local/bin/mmsg`. The mangowm pacman package and `/usr` are untouched.

## Commits (oldest first)

| Commit | What |
| :--- | :--- |
| `63a432e3` | Vendor `~/Projects/scroll/subprojects/wlroots` (scroll `ff4f031a`, wlroots 0.21.0-dev) as `subprojects/wlroots`. This is a plain copy, not a symlink or submodule. |
| `eea9214e` | Build against it (static, forced fallback) and fix the API drift. |
| `7b0ecc18` | wlroots `types/scene/surface.c`: stop resetting the buffer radius on every commit unless the `view_data` scene callback claims the surface. mango sets the radius itself. |
| `dee99957` | Effects: blur, shadows, rounded corners, decorations as borders, layer blur/shadows, overview cards, workspace overview, background-effect protocol. |
| `2f11ed3c` | HDR: `sdr_nits` dispatch and option, EDID-derived HDR metadata with rule overrides, `hdr`/`hdr_supported`/`sdr_nits` in the IPC JSON. |
| `d5a65c0b` | No blur on close/fade snapshots. Reload skips unmanaged clients. |
| `2ed1e864` | `sdr_gamut` dispatch and option (the other mango-side part of scroll `8f5af018`). |
| `24b0d2a4` | Docs and sample config. |

Correction to the `63a432e3` message: in this wlroots, **blur exists only in
the Vulkan renderer**. GLES2 does rounded corners, borders and shadows, but no
blur.

## Build

```sh
meson setup build -Dbuildtype=release && ninja -C build
```

`meson.build` uses:

```meson
dependency('wlroots-0.21', fallback: 'wlroots', default_options: [
  'default_library=static', 'renderers=gles2,vulkan', 'backends=drm,libinput',
  'xwayland=enabled', 'examples=false', 'werror=false'])
```

Local build (2026-12-11): the `build/` dir is configured with
`meson configure build -Dc_args="-march=x86-64-v3"`, which also reaches the
vendored wlroots subproject (check `compile_commands.json`). The binary then
needs an x86-64-v3 CPU. After `rm -rf build`, pass it again at setup:
`meson setup build -Dbuildtype=release -Dc_args=-march=x86-64-v3`.

`force_fallback_for=wlroots-0.21` is set, so a system wlroots-0.21 is never
picked up. Subproject `default_options` only apply at the first configure:
after changing them, `rm -rf build`.

`werror=false` is needed because of a harmless `-Wswitch` warning at
`types/scene/wlr_scene.c:2205` ("case value 0 not in enum").

## API drift fixed (`eea9214e`)

- `wlr_scene_node_coords()` and node positions are doubles. Call sites use
  double temporaries and `lround`: `animation/client.c`, `animation/layer.c`,
  `switcher.c`, `manage/client.c`, `manage/layer.c`, `text-input.c`, and
  `common/scene_node.c` (hit testing).
- `wlr_xdg_decoration_manager_v1_create(display, 2)`.
- Foreign-toplevel image capture uses `events.capture_request` and
  `..._request_event`.
- Output image capture requests must now be accepted by the compositor:
  `handle_new_output_capture_request` in `manage/misc.c` creates a raw-output
  source. Without it, grim does not work.
- Static wlroots exports internal symbols that clash with mango's. These were
  renamed with a `mango_` prefix: `handle_keyboard_key`, `handle_switch_toggle`,
  and `handle_tablet_tool_{axis,proximity,tip,button}`.
- New scene node types (`DECORATION`, `SHADOW`) are handled in snapshots and hit
  testing. A decoration takes input only in its border band.
- `dim-node`/`text-node` no longer `#include` scenefx headers, even if a system
  scenefx is installed.

## Options (same names, defaults and clamps as `main`)

| Option | Implementation here |
| :--- | :--- |
| `blur` | `wlr_scene_buffer_set_blur()` on the client's main surface buffer. It blurs behind the non-opaque part of the buffer box, minus the rounded corners. |
| `blur_layer` | Same flag on top/overlay layer-surface buffers (not bottom/background). |
| `blur_optimized` | **No-op**, accepted for compatibility. This wlroots has no wallpaper-only blur cache, so every blur samples what is really below it. |
| `blur_params_num_passes` | scene blur `passes` (clamped 0-8). |
| `blur_params_radius` | scene blur `size` (sample offset per pass). |
| `blur_params_noise` / `_brightness` / `_contrast` | Same-named scene blur parameters. |
| `blur_params_saturation` | **Approximate**: `vibrancy = clamp(saturation - 1, 0, 1)`. Values below 1 do not desaturate. |
| `shadows`, `shadow_only_floating` | `wlr_scene_shadow` as a sibling of the border decoration. wlroots cuts the window out, so translucent windows do not show their own shadow. |
| `layer_shadows` | Top/overlay layers with `exclusive_zone == 0` (as on main). An invisible anchor decoration gives the shadow its box and radius. |
| `shadows_size`, `shadows_blur`, `shadows_position_x/y`, `shadows_color` | Shadow box = window box grown by `size`, moved by the offset. `shadows_blur` is the shadow's blur. The colour is premultiplied and follows the window's fade-in opacity. |
| `border_radius` | Buffer `radius_top`/`radius_bottom`, decoration `border_radius` (borders follow it), dim overlay, overview cards and workspace-overview previews (scaled). |
| `no_radius_when_single`, `monocle_no_radius` | As on main (`client_corner_radius()`). |
| window rule `no_blur` / `no_shadow` / `no_radius` | As on main. Note: `no_radius` was parsed but never applied on main. Here it works. |
| layer rule `no_blur` / `no_shadow` | As on main. |
| `sdr_nits` (new, global) | PQ reference white, 80-1000, default 203. Applied at startup; on reload only if the value in the config changed, so a live `sdr_nits` dispatch survives reloads. |
| `sdr_gamut` (new, global) | SDR gamut stretch on PQ outputs, 0-1, default 1 (the wlroots default). Same reload rule as `sdr_nits`. |

The scene blur style is set in `reset_blur_params()` (`config/reapply.c`),
which runs at startup and on every reload. It also re-applies blur, radius,
borders and shadows to existing windows and layers.

`ext-background-effect-v1` (version 1, blur capability) is advertised. Shells
such as quickshell can request a blur region, independently of
`blur`/`blur_layer`.

## Dispatchers and IPC

- `mmsg dispatch sdr_nits,<80-1000>`: sets the reference luminance, notifies
  color-management clients (`wlr_color_manager_v1_notify_preferred_changed`),
  and redraws every output fully. Out-of-range values are logged and ignored.
- `mmsg dispatch sdr_gamut,<0-1>`: same pattern.
- `mmsg get all-monitors` and `mmsg get monitor <name>` gain:
  - `"hdr"`: bool, PQ actually applied. Same value as the existing `"is_hdr"`,
    which is kept.
  - `"hdr_supported"`: bool.
  - `"sdr_nits"`: number.
  - `"sdr_gamut"`: number.

## HDR metadata (`ext-protocol/hdr.c`)

The defaults come from the EDID (`output->hdr_target_luminance`,
`output->default_primaries`), as in scroll `8f5af018` and gamescope:

- mastering primaries = the panel's own
- mastering min = the EDID minimum
- mastering max = max_cll = max_fall = the EDID max frame-average

`monitor_rule` values override this field by field:

- `hdr_max_lum` sets the mastering max and max_cll.
- `hdr_max_avg_lum` sets max_fall.
- `hdr_min_lum` sets the mastering min.

"Unset" means `0` for the first two. For `hdr_min_lum` it means `-1`, which is
now the default, so `0` can be set explicitly. Vendored `backend/drm/atomic.c`
scales the minimum correctly, so the old 0.20 underflow note was dropped from
the docs.

## Workspace overview and overview

- **Live projections** (`workspace_overview/client_effects.c`, rewritten).
  Each projected client gets a clip subtree. Its `output_box` is the
  cell/monitor clip in layout coordinates. The subtree holds:
  - a decoration (border with scaled width and radius)
  - a shadow (size, offset and blur scaled)

  The projected surface buffers get a scaled radius and the blur flag. The
  same code serves the drag card (`manage/drag_drop.c`).
- **Background blur** (`workspace_overview.c`): with `blur=1`, a fully
  transparent dim-node buffer with the blur flag covers the overview, so the
  background/bottom layers (wallpaper) show through blurred. This replaces
  main's scenefx blur node; the `rootcolor` rect becomes transparent as on
  main.
- **Plain overview cards** (`overview/overview.c`):
  `overview_card_set_radius()`.
- **Offscreen cell textures** (`offscreen_texture.c`): unchanged from wl-only
  apart from `c->border` becoming a decoration pointer. They still draw square
  frames with no radius, shadow or blur. main behaves the same way: its
  offscreen path never had effects.

### HDR (PQ) risks of the offscreen textures

These are reasoned from the code and partly tested with a fake-HDR headless
build (see Verification). Real testing on DP-1 is still to do.

- Cell textures are rendered into 8-bit `ARGB8888` buffers with
  `wlr_renderer_begin_buffer_pass(..., NULL)`, i.e. an sRGB target with no
  output colour transform and no luminance multiplier.
  - Source textures pass their own transfer function and primaries, so SDR
    windows are encoded correctly.
  - The result is shown as an ordinary sRGB scene buffer, so on a PQ output it
    gets the same `sdr_nits` / `sdr_gamut` mapping as live SDR windows.
    **SDR previews therefore match live windows.**
- **PQ (HDR) client content** (HDR games, mpv in HDR) inside an *offscreen*
  cell is converted into that sRGB target. Highlights above SDR white clip to
  1.0, and the content may look darker or flatter than the live window. The
  previews are also 8-bit, so wide-gamut detail and smooth gradients band.
  - **Live projections** (the cells being shown live) are ordinary scene
    buffers and are colour-managed correctly.
- `sdr_nits` changes do not invalidate already-rendered offscreen textures.
  They are sRGB, so no re-render is needed: the mapping happens at composite
  time.
- If this becomes a problem, there are two fixes:
  - render cells into an fp16/10-bit buffer with a linear or PQ image
    description, and tag the cell scene buffer with that transfer function;
  - or keep HDR clients on the live path.

## Known differences from main / approximations

- **Blur:**
  - region-based, with no strength or alpha;
  - does not fade with open/close animations;
  - a fading window (opacity < 1) is blurred over its whole box;
  - closing-window snapshots are never blurred (same as main);
  - Vulkan only.
- **Only two corner radii** (top, bottom) per buffer. Windows are clipped to
  their monitor through `output_box` on the client tree instead of cropping
  the buffer, so windows hanging off a screen edge (scroller) keep clean
  corners.
  - Transient notches remain possible during *scaled* animation frames.
  - XWayland windows still use the old crop path and can show square corners
    at a screen edge.
- **Window clip on multi-monitor setups.** The `output_box` clip means a
  floating window straddling two monitors is cut at its own monitor's edge
  (except where `client_is_ignore_output_clip()` says otherwise). main draws it
  across both. This does not matter on a single monitor.
- **Snapshots:**
  - Close/fade snapshots keep the buffer radius but drop the border and shadow.
  - main also drops the border, and creates its shadow snapshot disabled.
- **Layer shadows use `border_radius`,** not the shell's own corner radius
  (same as main).
- **`ext-background-effect` blur regions** are in surface coordinates. On
  scaled workspace-overview projections they are not rescaled (main had no
  such protocol).

## Verification (2026-12-04)

Headless runs used `WLR_BACKENDS=headless`, `env -i` (no DBus), and a scratch
`XDG_RUNTIME_DIR`. Clients were kitty (one with `background_opacity=0.35` as a
floating window), mpv showing an image, and fuzzel as an overlay layer. Every
screenshot was taken with grim and inspected.

- **Vulkan:**
  - rounded corners, borders following the radius, and shadows on tiled and
    floating windows;
  - blur behind the translucent floating kitty;
  - blur and shadow behind fuzzel with `layer_shadows=1` enabled by
    `reload_config`;
  - scroller windows half off both screen edges, cleanly clipped.
- **Workspace overview:**
  - `toggleworkspaceoverview,all` (3x3 grid) and `scroll_all` with
    `workspace_overview_scroll_direction=vertical`;
  - previews with radius, border, shadow and blur;
  - a mid-zoom frame of the open animation, with effects intact.
- **Plain `toggleoverview`:** cards with radius, borders and shadows.
- **Animations:** `animations=1` with 2 s durations, open and close bursts.
  Closing snapshots are rounded and unblurred.
- **GLES2:** radius, borders and shadows; no blur, as expected; no errors.
- **IPC and config:**
  - `mmsg dispatch sdr_nits,200` succeeds and JSON shows `"sdr_nits":200`;
  - `sdr_nits,5000` is rejected;
  - `get monitor HEADLESS-1` shows the new fields;
  - `mango -p` passes.
- **Fake HDR:** a scratch build (not committed) where the headless backend
  advertises BT2020+PQ and accepts image descriptions. With
  `monitor_rule=...,hdr:1`:
  - the output comes up with `"hdr":true`;
  - grim captures come out SDR-converted: UI pixels are identical to the SDR
    run and do not change between `sdr_nits` 203 and 400;
  - the workspace overview renders under PQ.

  This does not test the panel itself; test on DP-1.

## Rebasing onto a new wl-only release

```sh
git fetch origin
git rebase origin/wl-only        # on branch hdr-effects
```

- **Conflicts** most likely land in:
  - `src/animation/client.c` (border/shadow drawing)
  - `src/manage/client.c` (map, border colour)
  - `src/workspace_overview/*`
  - `src/config/option_defs.c`
  - `include/mango/config/parse.h`
  - `src/ext-protocol/hdr.c`

  0.19.10 (2026-12-05): upstream `dd161d7f` restored its older surface clip
  (`client_set_surface_clip` + `client_clip_surface_to_monitor`) and dropped
  the per-buffer clip our effects commit had extended. The output-box uncrop
  now lives in `client_uncrop_surface_clip()`, called before each
  `client_set_surface_clip` in `client_set_clip`; `BufferData.monitor_crop`
  and the `window_clip` argument of `buffer_set_effect` are gone.

  Keep upstream's logic and re-apply the effect calls:
  - `client_draw_border`/`client_draw_shadow` in every `client_set_clip` path
  - `client_apply_surface_effects`
  - `layer_apply_effects` on layer commit

  0.19.11 (2026-12-06): two conflicts. `meson.build`: take upstream's version
  and keep the `force_fallback_for=wlroots-0.21` line. `client_effects.c`:
  upstream `f9010865` (no border when `bw == 0`) edited the four-rect border
  our effects commit replaces with a decoration; ours already does
  `bw > 0 ? MANGO_MAX(1, ...) : 0`, so take ours. The new drag-card group bar
  (`070d5013`) and bar-in-its-tag capture (`76b97aa9`) built as-is and add no
  signal listeners.

  0.19.12 (2026-12-07): only the `meson.build` version line conflicted. The
  new early-clip in `client_set_animated_geometry` (`7badf609`) called
  `wlr_scene_node_coords` with `int32_t` pointers; it now reads doubles and
  rounds them. The upstream commits add no signal listeners or scene rects.

  0.19.13 (2026-12-09): upstream was only the version bump; only the
  `meson.build` version line conflicted. No code changes.

  0.19.13 + 3 (2026-12-10, upstream `8e57d7af`): `8e57d7af` ("format
  code") reordered includes, so the effects commit conflicted on the
  `#include` block of `workspace_overview.c`. Keep both upstream's includes
  and our `mango/draw/dim-node.h`. `2c2d754d` (overview opacity damage) and
  `cde2db4e` (`is_maximized` window rule) applied as-is and add no signal
  listeners. Headless Vulkan and GLES2 checks passed; overview screenshots
  are identical to the 0.19.13 build.

  0.19.13 + 5 (2026-12-10, upstream `1fa602d7`): clean rebase, no
  conflicts. `5595f62a` always creates the drag card in
  `LyrSpecialOverlay` (was `LyrOverlay`, reparented over the overview);
  `1fa602d7` lets `togglejump` take `current`. Neither adds signal
  listeners, scene rects or `wlr_scene_node_coords` calls. Headless
  Vulkan and GLES2 screenshots (tiled + floating translucent kitty, fuzzel,
  `toggleoverview`, wsov `all`/`scroll_all`) are byte-identical to the
  previous build; `sdr_nits` IPC and `mango -p` pass. Run kitty with
  `-o remember_window_size=no` and a fixed `initial_window_*` in these
  checks: its remembered size otherwise changes floating geometry between
  runs.

  0.19.13 + 6 (2026-12-10, upstream `befeded0`): clean rebase.
  `befeded0` also disables the replaced client's `tab_bar` node in
  `client_replace` (swallow); no signal listeners or scene rects. Headless
  screenshots byte-identical to the previous build on Vulkan and GLES2.

  0.19.14 (2026-12-11, upstream `fb7a3d1e`): only the `meson.build`
  version line conflicted (keep the `force_fallback_for` line). `4770124a`
  (swallow tab bar) and `43915de3` (overview focusdir) are one-line changes
  with no signal listeners, scene rects or `wlr_scene_node_coords` calls.
  `mango -p` passes on the live config; headless Vulkan and GLES2 start.

  0.19.15 (2026-12-13, upstream `1952f686`): again only the `meson.build`
  version line. `6a5e3ab8` moves the `c->bw` / `check_hit_no_border` block to
  the top of `resize()`; it auto-merged into our `client.c` (the block now
  appears once, before the scroller branch). `b58f684d` (focusstack
  stack_next/prev) and `c3e63d77` (empty exec) add no signal listeners, scene
  rects or `wlr_scene_node_coords` calls. `mango -p` passes on the live
  config; headless Vulkan and GLES2 start and answer `mmsg get version`.
  0.19.16 (2026-12-16, upstream `acc40ea6`): `meson.build` version line plus
  `src/animation/client.c`. `06e57195` ("smoother animation scale") removed
  `buffer_set_effect`/`scene_buffer_apply_effect` and the `factor` argument of
  `client_set_clip`, and scales Wayland clients with a scene-tree filter
  (`client_update_wayland_clip`). Our corner radius and blur used to be applied
  from `buffer_set_effect`, so `client_apply_surface_effects(c)` is now called
  directly at both ends of `client_set_clip` (early no-animation path and the
  end). `client_uncrop_surface_clip` now feeds `client_update_wayland_clip`
  instead of `client_set_surface_clip`. The new `wlr_scene_node_coords` call in
  `client_wayland_scale_data` reads doubles.

  0.19.18 (2026-12-20, upstream `8daa4e51`, 8 commits incl. 0.19.17): only the
  `meson.build` version line conflicted (keep `force_fallback_for`). The
  hot-plug monitor-state feature was reverted upstream (`3d71ec8f`, removes
  `monitor_state.c`); the client-overview animation options (`d0c94fa9`,
  `527a8f6f`) and the horizontal slide-out (`5b90e9cb`) add no signal
  listeners, scene rects or `wlr_scene_node_coords` calls. The scale crash fix
  (buffer destroy listener) applied as-is: upstream still has the per-surface
  buffer pointer. Headless Vulkan and GLES2 desktop and overview shots are
  byte-identical to the previous build; the ii glass sidebar in HDR with night
  light differs only in clock pixels; captures stay free of night light;
  `mango -p` passes on the live config.
- **New `wlr_scene_node_coords` / position call sites** fail to compile
  (double pointers). Fix them as in `eea9214e`.
- **New mango functions named like wlroots internals** fail at link time with
  "multiple definition". Prefix them with `mango_`. To find clashes:
  `nm -g build/subprojects/wlroots/libwlroots-0.21.a | grep ' T '` against
  mango's objects.
- **If upstream adds new `wlr_scene_rect` borders or effects**, port them to
  `wlr_scene_decoration` / buffer radius.
- **To refresh wlroots from Scroll** (never modify `~/Projects/scroll`):

  ```sh
  rm -rf subprojects/wlroots
  cp -a ~/Projects/scroll/subprojects/wlroots subprojects/
  ```

  Then:
  - re-apply `7b0ecc18` (`git cherry-pick` or by hand in
    `types/scene/surface.c`);
  - commit, naming the Scroll commit;
  - `rm -rf build` and rebuild.
- **After rebuilding:**
  - re-run the headless checks above (vulkan and gles2, overview, wsov
    `all`/`scroll_all`, `sdr_nits`, `-p`);
  - reinstall to `~/.local/bin` (copy to a temp name, then `mv`, keeping a
    dated `.bak-` copy).

## Branch `scanout-colorop` (2026-12-15, local only)

On top of `hdr-effects`: direct scanout of **SDR** buffers on an **HDR (PQ)**
output, with the SDR -> PQ conversion done by the display hardware through the
primary plane's KMS colour pipeline (`DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE`,
kernel 6.19+, amdgpu DCN 4.0.1 here).

| Commit | What |
| :--- | :--- |
| `5cbf549c` | Gamma 2.2/sRGB EOTF -> multiplier (`sdr_nits`/80, PQ 125 units) -> 3x4 matrix (sdr_gamut -> BT.2020) -> PQ 125 inverse EOTF, same math as the Vulkan composite path. `COLOR_PIPELINE` is written on every primary commit (0 when composing). Refused while the HW cursor is visible. |
| `eb2858d1` | The cap hides `COLOR_ENCODING`/`COLOR_RANGE`; only require them for YCbCr, or every scanout fails. |

Opt-outs: `WLR_SCENE_NO_PLANE_COLOR=1` (feature off), `WLR_DRM_NO_COLOR_PIPELINE=1` (cap not set).
Verified 12-15 with WuWa: plane shows the game's XB30 buffers with the pipeline on
(mult 6.0 = 480 nits), Bypass when the cursor/menu forces composition, no visible
change on an Alt (cursor) A/B. Known: one amdgpu `ASSERT(false)` WARN in
`dcn401_set_mcm_luts` (shaper given as distributed points) on first activation; harmless.
Games need `WAYLANDDRV_DIRECT_TOPLEVEL=1` (wineland) for a single fullscreen surface.

## Client HDR target from the monitor rule (2026-12-15)

Like KWin's "peak brightness" override (`DrmOutput::createColorDescription`,
`maxPeakBrightnessOverride`): `hdr_max_lum` / `hdr_max_avg_lum` / `hdr_min_lum`
in a `monitor_rule` now also become the output's `hdr_target_luminance`, which
wlroots sends to clients as wp_color_management `target_luminance` /
`target_max_cll` / `target_max_fall` (surface preferred and output
descriptions). Before, the rule only changed HDR_OUTPUT_METADATA and clients
kept the EDID's conservative figure (446 nits on the XG27). Unset fields fall
back to the EDID values, which `handle_new_output` saves before any override;
the HDR_OUTPUT_METADATA default (EDID max-FALL for every level) reads the saved
values, so it is unchanged.

- `hdr_update_client_target()` (hdr.c), called from `output_enable_hdr` on
  startup, reload and `togglehdr`; re-sends preferred descriptions to visible
  surfaces and `image_description_changed` to output descriptions.
- vendored wlroots: `wlr_scene_surface_update_preferred_image_description()`
  exported from scene/surface.c, and an output commit with
  `IMAGE_DESCRIPTION` forces the scene outputs update, so surfaces get a new
  preferred description when HDR is toggled (they used to keep the old one
  until they changed outputs).

Headless can't commit image descriptions (pre-existing, installed build too), so
the headless check only covers the code path + reload; verify on DP-1 with the
color-management probe (target_luminance max should equal hdr_max_lum).

## KWin-style HDR: capture roll-off, tone mapping, night light (2026-12-15)

Ported ideas from KWin (master cdc78f4: `ColorPipeline::create`,
`ColorTonemapper`, night light via the colour pipeline, tone-mapped
screenshots). Measured headless with `WLR_HEADLESS_HDR=1` (d257c73d) and the
color-management test clients in `~/Documents/hdr-test/cm-probe/`.

| Commit | What | Opt-out |
| :--- | :--- | :--- |
| `ae3ac4a7` | Vulkan texture shader: `wlr_render_texture_options.tone_map` (knee, then max(RGB) compression with slope 1, hue kept; max over BT.2020 optional) | - |
| `70a2da23` | HDR->SDR capture (screencopy + ext-image-copy-capture, already in the vendored Scroll wlroots): HDR region rolls off into SDR white instead of clipping; SDR content exact | `WLR_CAPTURE_NO_TONEMAP=1` |
| `78fb8924` | Composite: PQ surfaces whose max_cll (else mastering max) exceeds the output target peak are compressed into it. No metadata = untouched. Direct scanout skips it | `WLR_SCENE_NO_TONEMAP=1` |
| `3ca07be5` | Night light on PQ outputs: gamma LUT full-scale values -> linear factors on the panel's native channels in the composite matrix; KMS LUT cleared while HDR; non-identity keeps scanout off | - (identity LUT = no effect) |

Headless numbers (pass criteria):
- tone map (after the `fmaxf(target, sdr_nits)` fix below), sdr_nits 446, peak 446, max_cll 1000: 1000/400/300 nits -> 255/236/213 (off 255/243/213); sdr_nits 480, max_cll 480: identical to off (clients are told 480, so no second tone map).
- Fix commit: the threshold is the target clients are told, `max(hdr_target_luminance.max, sdr_nits)` (wlr_color_management_v1 never reports a target below SDR white). The first version compared against 446 alone, so at sdr_nits above 446 (the slider goes to 480) content that tone-mapped to the advertised target was compressed again.
- capture, sdr_nits 240: PQ 446/240/120 -> 255/242/186 (clip 255/255/186); SDR white 255.
- night light, gammastep -O 3500 in HDR: white -> 254/198/139 = 255 * factors^(1/2.2).
- SDR outputs: identical to the previous build. Vulkan validation: 0 errors.

## KWin extras: eavesdrop, shake, magnifier, global shortcuts, render timing (2026-12-15)

All off by default. Headless tests (virtual keyboard/pointer clients, XI2
raw listener, private D-Bus session with xdg-desktop-portal, and the
`WLR_HEADLESS_VBLANK=1` vblank clock from `c198c501`).

| Commit | What | Option / use |
| :--- | :--- | :--- |
| `9e6177eb` | Copy keys (and extra mouse buttons) to Xwayland while a Wayland window has focus, for X11 apps' global hotkeys (KWin "Legacy X11 app support") | `xwayland_eavesdrop=0..3`, `xwayland_eavesdrop_mouse` |
| `a1268070` | Shake the mouse to find the cursor (KWin ShakeDetector, 2 s, +1 per shake) | `shake_cursor`, `_sensitivity`, `_magnification` |
| `fc8184f1` | Screen magnifier, proportional tracking (input needs no remap), `wlr_scene_output_set_zoom` in the vendored scene | `magnify,+0.5` / `-0.5` / `1` |
| `99ae3ed3` + this | `hyprland-global-shortcuts-v1` so xdg-desktop-portal-hyprland serves the GlobalShortcuts portal; fires through shortcut inhibitors | `bind[p]=...,global,<app_id>:<id>`, `mmsg get global-shortcuts` |
| `f7831c24` | Late compositing: render at next vblank - budget (timerfd), auto budget from CPU+GPU frame times + margin that learns from missed vblanks | `max_render_time=0/auto/N`, `mmsg get monitor` -> `render_timing` |

Headless numbers:
- eavesdrop mode 1: F9 reaches the X root, `a`/Ctrl+a do not; mode 2 adds Ctrl+a; side button with `_mouse=1`, never left.
- shake: 13x22 -> 65x106 cursor, back after 2.5 s; slow moves do nothing.
- magnify 2 at x=640: bar edges 334/654 -> 28/668; at x=0 -> 28/669; 4x -> 56.
- global: protocol pressed/released 300 ms apart for a 300 ms key; portal end to end (Registry, CreateSession, BindShortcuts) -> Activated/Deactivated 400 ms apart.
- render timing at 60 Hz: composite->vblank 16.08 ms off, 1.75 ms auto (0 missed), 3.98 ms with 4; 0.05 ms budget -> misses detected.

RemoteDesktop (not mango code): xdg-desktop-portal-luminous 0.1.22 works over
mango's virtual keyboard/pointer, but its default dmabuf capture is black on
the Vulkan renderer (gbm buffers with modifier INVALID: "Format XR24 can't be
used with modifier INVALID"); `LUMIOUS_HEADLESS=1` (shm) gives correct frames.
The xdg-desktop-portal RemoteDesktop session uses the ScreenCast backend, so
routing it means ScreenCast=luminous too.

## HDR night light: fullscreen scans out without it (2026-12-16)

3ca07be5 kept direct scanout off while a non-identity night light was set, so a
fullscreen game on the HDR output always composited at night. Now, when the
render list is a single buffer covering the whole output, scanout is tried
despite the night light: the game scans out untinted (SDR->PQ plane pipeline),
and whenever it composites (cursor, menu, windowed, scanout test failure) the
night light is back. On HDR outputs the scanout path no longer pushes the gamma
LUT to KMS (it would land on PQ code values). Night light changes during
scanout are tracked in seen_hdr_gamma_factors, so they damage/log once instead
of every frame. Opt-out: `WLR_SCENE_NIGHT_LIGHT_NO_SCANOUT=1` (old behaviour).
Headless HDR (gammastep 3500 -> 5000 while fullscreen): scan-out stays enabled,
one log line per change; windowed white = 253/229/206 = 255 * factors^(1/2.2).

## HDR: hardware cursor over SDR->PQ plane scanout (2026-12-16)

5cbf549c refused the plane colour pipeline whenever the hardware cursor was
visible: on amdgpu the cursor is blended in the primary plane's DPP, before its
colour pipeline, so the regular cursor buffer (already PQ-encoded for the HDR
output) would be converted twice. Games that show a cursor (Dota 2, menus in
ZZZ/SP) therefore always composited. Now, on PQ outputs, the cursor is also
rendered as SDR (gamma 2.2, sRGB primaries, `cursor_sdr_swapchain`) and handed
to the DRM backend next to the PQ one (`wlr_output.cursor_sdr_buffer`, only set
during `impl->set_cursor`). While the primary plane's SDR->PQ pipeline is
active, the cursor plane scans out the SDR rendering and the pipeline converts
it like the game; when composing, the PQ cursor is used as before. The previous
SDR fb is kept so the one on screen isn't re-rendered into. If the kernel
refuses the combination, the atomic test fails and it composites as before.
Opt-out: `WLR_DRM_NO_SDR_CURSOR=1` (no SDR cursor, so the old refusal applies).
Needs a check on real hardware: cursor colour/brightness while a game with a
cursor scans out (screenshots can't show it, capture forces composition).

## HDR night light in the plane colour pipeline (2026-12-17)

KWin-style: on PQ outputs, night light is now folded into the plane colour
pipeline's 3x4 matrix, so an SDR fullscreen game scans out (pipeline 218)
*with* night light, instead of acc238c4 dropping it. The matrix is the exact
composite chain: native->dst * diag(factors) * sRGB->native * src->sRGB (the
texture pass then the output pass); headless check with gammastep 4000 K and
P3 native primaries: scanout matrix x multiplier matches composite to 8.6e-8.
The SDR cursor (7ec3b297) goes through the same pipeline, so it gets night
light too, like when composing.

A buffer that scans out as is (native PQ, no pipeline) can't carry night
light: as before, it scans out without it only when fullscreen
(`WLR_SCENE_NIGHT_LIGHT_NO_SCANOUT=1` blocks that), otherwise it composites.
Opt-out of the pipeline part: `WLR_SCENE_NO_NIGHT_LIGHT_PLANE=1` (back to the
acc238c4 behaviour).

## Accessibility colour filters (2026-12-17)

KWin-style colour filters: `color_filter=<none|grayscale|protanopia|deuteranopia|tritanopia>`
(global option, same reload rule as `sdr_gamut`) and `mmsg dispatch color_filter,<name>`
(naming the active filter again turns it off, so one bind toggles). IPC
`get all-monitors`-level `"color_filter"` string next to `sdr_gamut`.

A row-major 3x3 matrix in linear sRGB (`wlr_color_set_filter`), applied in the
output pass's matrix when composing (HDR: right after the night-light chain,
before the luminance scale; SDR outputs: a matrix stage before the gamma 2.2
inverse EOTF) and, on PQ outputs, folded into the plane colour pipeline matrix,
so SDR games keep direct scanout with a filter on. Buffers that scan out as is
(native PQ, SDR outputs) composite while a filter is on. Grayscale = BT.709
luminance; colour-blindness = daltonisation (Fidaner, LMS), x + E(x - sim(x)) in
one matrix, rows sum to 1. Not included: invert (needs an offset the composite
matrix can't take). The PQ hardware cursor is not filtered while composing (it's
on its own plane), but the SDR one is during scanout.

Headless check (kitty #c03020 at 192/48/32): HDR grayscale 104/104/104,
deuteranopia 196/108/152, tritanopia 188/0/255, toggle back 192/48/32; SDR
output the same within 2-4; HDR fullscreen keeps scanout, SDR composites.

## HDR night light: stop the commit loop (2026-12-17)

On PQ outputs the gamma LUT is only read as night-light factors (69ebde1b) and
never goes to KMS, so nothing cleared `gamma_lut_changed` after gammastep set
it: `wlr_scene_output_needs_frame` stayed true and mango committed on every
frame event, idle or not. ~280/s at vblank pace on the desktop, and with
tearing (async flips complete at once) 4500-6500 commits/s while a game
scanned out at ~146 fps (uprobes, ZZZ 12-17: needs_frame returned 1 on every
call, game surface commits 146/s, page flips 4684/s). That was the
"tearing commit loop" (~16-20% of a core). Now the flag is consumed on PQ and
remembered (`hdr_gamma_deferred`) to re-apply the LUT to KMS when the output
goes back to SDR. Headless HDR + gammastep: idle commits 62/s -> 3/s, night
light still follows changes (white 254/210/165 at 4000 K, 254/164/73 at 2500 K).

## Liquid glass lens for layer blur (2026-12-17)

`layer_rule=blur_lens:1` bends a layer's ext-background-effect blur near its
edges, like the thick rim of a glass slab (macOS Tahoe / iOS 26 Liquid Glass):
the last up pass of the blur is redone through a lens that samples from
further inside the shape, quadratically more towards the edge, with red and
blue bent by 1 +/- `blur_lens_chroma` for a slight colour split. Sampling
inwards never reads what's next to the panel (a hug sidebar's top edge would
otherwise pull the bar in), and only sample positions move, so HDR needs
nothing. The region comes as pixman bands, rounded corners as rows of their
own: wlr_scene splits the whole (undamaged) region into connected parts and
takes each as a rounded box, radius = rounded rows above the first full-width
row; parts without one get no lens, and edges at the output border stay flat.
The blur margin grows by strength * (1 + chroma) so damage still covers it.
Options `blur_lens_strength`/`_width`/`_chroma` (14/24/0.3); off unless a
layer rule asks for it. Only Vulkan; GLES2 ignores it like blur.

Follow-up (same day), after KWin's Better Blur glass fork (kwin-effects-glass,
used by macos-tahoe-liquid-kde), which also samples inwards: the bend follows
its circular bevel ("concave factor" 1 - sqrt(1 - smoothstep(t)^2)) instead of
t^2, the bevel gathers light (`blur_lens_edge_light`, 0.5: the edge gets up to
that fraction of its own colour added, so it glows in the colours behind it),
the whole box magnifies slightly (`blur_lens_magnify`, 0.02), and small boxes
get a rim to scale (at most 40% of the shorter side). Up to 32 boxes per
surface. The blur margin also covers the magnification.

Glass tiles (2026-12-17, branch `glass-legibility`): readability inside the lens
pass, from ii's liquid-glass shader. `blur_lens_legibility` (0 = off) pulls the
gamma-encoded luma towards `blur_lens_luma`, keeping chroma (scaled by up to
0.6, gamut-limited); at the rim (edge = 0.85 * concave) only extremes are
tamed. Runs before the edge light, also on the flat inside; values above 1
(blur brightness > 1, HDR highlights) are scaled down to SDR white first, so a
white window (1.1 after prepare) is tamed too and nothing jumps at 1.
Push constants lens_light.z/.w. `blur_lens_passes` blurs lens buffers with their
own pass count (margin uses the larger). Box split: up to 8192 rectangles
(was 1024; an 18-tile region needs ~709), radius also from the first row's
inset (r = i + 0.5 + sqrt(i), rows alone read 20 as 16), and an info log when
either limit is hit.

## Single-pixel buffers fading in went white (2026-12-20, branch `spb-opacity`)

kitty's first frame is a single-pixel buffer (its background colour, scaled
with a viewport). The scene renders those as a rect and scaled only alpha by
`scene_buffer->opacity`. The colour is premultiplied and the Vulkan renderer
divides by alpha, so on the first frames of the open animation (opacity near
0) the window showed as a white box. GLES2 showed a fainter flash. Fixed in
`types/scene/wlr_scene.c` by scaling r, g and b by the opacity too. Present
since at least 0.19.15; not from the 0.19.18 rebase or the scale crash fix.
Headless: first open frame 235 → 46 (Vulkan), 76 → 46 (GLES2); settled
desktop and overview byte-identical. The blank frames after it are kitty
drawing its background before the shell prints (not a compositor issue).

## Animation scale: forget a scene buffer when it is destroyed (2026-12-19)

Upstream's smoother animation scale (f356882f) keeps, per surface of a scaling
client, the surface's scene buffer, and replays the scale on every commit of
that surface. The state lives as long as the wl_surface, but the scene buffer
can be destroyed first (a subsurface or popup going away while the surface
lives on); the next commit then walked the freed node's parents and mango
crashed in `wayland_scene_tree_offset` (seen with Firefox open). The state now
listens to the buffer node's destroy signal and drops the pointer, so the
replay skips that surface until it has a buffer again.

## HDR captures without night light (2026-12-20)

KWin-style: screenshots and screen casts don't carry night light. On SDR
outputs night light is the KMS gamma LUT, so it never reaches a buffer. On PQ
outputs it is composited into the output buffer (native->dst * diag(f) *
sRGB->native, in the output pass, after blur and the lens have sampled the
blend buffer), and captures read that buffer. wlr_scene now records the
factors it composited (`wlr_output.capture_night_light`; 1 after a direct
scanout, whose buffer is the client's own) and the HDR->SDR capture
conversion applies native->dst * diag(1/f) * dst->native to the decoded
buffer first, through a new `wlr_render_texture_options.src_color_matrix`
(Vulkan only). The screen is unchanged; only the capture conversion differs.

Fades: any change of the factors damages the whole output (the existing
`seen_hdr_gamma_factors` check), and the damage ring then redraws every
swapchain buffer in full, so a buffer never mixes regions composited with
different factors and one factor per frame is exact.

Covered (headless HDR output, gammastep):

| Path | Client used | Result |
| :--- | :--- | :--- |
| ext-image-copy-capture, shm | grim 1.5 (protocol checked with WAYLAND_DEBUG) | clean |
| wlr-screencopy, dmabuf | wf-recorder 0.6 (default) | clean |
| wlr-screencopy, shm | wf-recorder `--no-dmabuf` | clean |
| ext-image-copy-capture, dmabuf | no client here; same converted buffer as shm (`output_source_copy_frame`) | clean by code |
| xdg-desktop-portal-wlr (ScreenCast, Screenshot) | goes through the two protocols above | clean by code, live check pending |
| window captures (ext foreign toplevel) | own scene per window, no output pass | never had night light |
| 10-bit captures | the capture swapchain is the output's (10-bit) format, but the content is still the SDR conversion | clean |

Not covered, still see night light while an HDR desktop is composited:
- wlr-export-dmabuf (OBS wlrobs in dmabuf mode, old recorders): it exports the
  output buffer itself, raw PQ, with no conversion.
- KMS grabbers (Sunshine `capture = kms`, gpu-screen-recorder in KMS mode):
  they read the framebuffer on the plane, which is what the panel shows.
  Sunshine 2026.1214 also has `capture = wlr` (wlr-screencopy): clean, but it
  streams SDR only (Rec. 709) where kms streams HDR (Rec. 2020 PQ).

Precision (#c03020 and a 17-step grey ramp, largest per-channel error after
the inverse, 8-bit):

| Temperature | Grey ramp | #c03020 |
| :--- | :--- | :--- |
| 5201 K (in use) | 1 | 1 |
| 3500 K | 2 | 0 |
| 2700 K | 2 | 0 |
| 2400 K | 2 | 1 |
| 2200 K | 2 | 12 |
| 2000 K | 2 | 64 |
| 1900 K | not undone | not undone |

Below ~2400 K saturated colours drift (the 10-bit PQ buffer can't hold their
nearly-zeroed channels precisely enough for the inverse). At 1900 K gammastep
sets blue to 0: nothing is left to recover, so the capture is passed through
tinted, as before. Previous build at 3500 K: #c03020 -> 191/37/17, ramp error
up to 116.

Fade test: gammastep fading 6500 -> 3500 K, only a clock line changing, grim
looping (539 frames) and wf-recorder (ffv1, 285 frames): no frame off by more
than 2 (grim) / 3 (recording, a one-pixel ramp edge) outside the clock; the
previous build drifted through 31 tint levels, up to 116.

Live check (DP-1, 2026-12-20): a #c03020 window with a grey ramp, ii night
light at 5201 K and gammastep at 3500 K against off, in HDR and again with
the output switched to SDR (`togglehdr,off`): grim (ext-image-copy), the
xdg-desktop-portal Screenshot call (portal-wlr) and wf-recorder all within 2
levels of the night-light-off capture.

Direct scanout: with the plane colour pipeline, night light is applied by the
display after the framebuffer, and a native PQ buffer scans out without it, so
KMS grabbers see no tint while a fullscreen game scans out; only composited
frames carry it. For Sunshine (`capture = kms`, kept for HDR streams) a
`global_prep_cmd` pauses ii's night light during a stream (local config:
~/.local/bin/sunshine-nightlight, ii's `nightLight inhibit`/`uninhibit` plus a
watcher that uninhibits if Sunshine dies without running undo).

Glass: blur_lens and its legibility luma sample the blend buffer, before
night light: the ii glass sidebar over the wallpaper captures with 0 pixels
differing between night light on and off.
