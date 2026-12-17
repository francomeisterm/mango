---
title: Window Effects
description: Add visual polish with blur, shadows, and opacity.
---

## Blur

Blur creates a frosted glass effect for transparent windows.

| Setting | Default | Description |
| :--- | :--- | :--- |
| `blur` | `0` | Enable blur for windows. |
| `blur_layer` | `0` | Enable blur for layer surfaces (like bars/docks). |
| `blur_optimized` | `1` | Accepted for compatibility, **no effect** in this build (see below). |
| `blur_params_radius` | `5` | The strength (radius) of the blur: the sample offset of each pass. |
| `blur_params_num_passes` | `1` | Number of passes. Higher = smoother but more expensive. |
| `blur_params_noise` | `0.02` | Blur noise level. |
| `blur_params_brightness` | `0.9` | Blur brightness adjustment. |
| `blur_params_contrast` | `0.9` | Blur contrast adjustment. |
| `blur_params_saturation` | `1.2` | Blur saturation adjustment (approximate, see below). |
| `blur_lens_strength` | `14` | Liquid glass: how far the blur is bent at the edge, in pixels. `0` turns it off. Only for layers with `layer_rule=blur_lens:1`. |
| `blur_lens_width` | `24` | Liquid glass: how far in from the edge the bend reaches, in pixels. |
| `blur_lens_edge_light` | `0.5` | Liquid glass: light gathered in the bevel, the edge is brightened by up to this fraction of its own colour. |
| `blur_lens_magnify` | `0.02` | Liquid glass: the whole panel magnifies what's behind it by this fraction (`0`-`0.5`). |
| `blur_lens_legibility` | `0` | Liquid glass: pulls the brightness of what's behind the glass towards `blur_lens_luma` by this much (`0`-`1`), keeping its colour, so text on it reads over any window; the rim only has its extremes tamed. `0` leaves it. |
| `blur_lens_luma` | `0.5` | Liquid glass: the brightness `blur_lens_legibility` pulls towards (`0`-`1`, gamma-encoded): about `0.1` for light text, `0.97` for dark text. Change it with the theme through `setoption`. |
| `blur_lens_passes` | `0` | Liquid glass: blur passes for layers with `blur_lens`, so glass can be clearer than other blur. `0` uses `blur_params_num_passes`. |
| `blur_lens_chroma` | `0.3` | Liquid glass: colour split at the edge, `0`-`1` (red bends 1 + chroma times as far, blue 1 - chroma). |

> **Warning:** Blur has a relatively high impact on performance. If your hardware is limited, it is not recommended to enable it. To disable blur entirely, set `blur=0`.

### How blur works in this build

Effects come from the wlroots bundled with mango (Scroll's fork), not scenefx:

- **Vulkan only.** Blur is rendered by the Vulkan renderer
  (`WLR_RENDERER=vulkan`). With GLES2, rounded corners, borders and shadows
  still work, but nothing is blurred.
- A window is blurred behind the parts of its surface that are not opaque,
  minus the rounded corners. Windows that declare their whole surface opaque
  get no blur; a window that fades (opacity below 1) is blurred over its whole
  box. Blur has no strength of its own, so it does not fade in or out with
  open/close animations, and closing windows are not blurred.
- `blur_layer` blurs behind top and overlay layer surfaces (bars, launchers,
  notifications), not bottom/background ones. Shells can instead ask for blur
  behind an exact region with the `ext-background-effect-v1` protocol, which
  works whatever `blur`/`blur_layer` say.
- There is no wallpaper-only "optimized" blur, so `blur_optimized` does nothing.
  Every blurred region samples what is really below it.
- The parameters map onto the dual-kawase blur like this: `num_passes` →
  passes, `radius` → size, `noise`, `brightness` and `contrast` → the same
  names, and `saturation` → vibrancy = `saturation - 1`, clamped to 0..1.
  Values of `saturation` below 1 do not desaturate.
- The blurred area grows the redrawn area by `2 · radius · 2^passes` pixels
  around every change, so many passes with a large radius cost more than
  they used to.

---

## Shadows

Drop shadows help distinguish floating windows from the background.

| Setting | Default | Description |
| :--- | :--- | :--- |
| `shadows` | `0` | Enable shadows. |
| `layer_shadows` | `0` | Enable shadows for layer surfaces. |
| `shadow_only_floating` | `1` | Only draw shadows for floating windows (saves performance). |
| `shadows_size` | `10` | Size of the shadow. |
| `shadows_blur` | `15` | Shadow blur amount. |
| `shadows_position_x` | `0` | Shadow X offset. |
| `shadows_position_y` | `0` | Shadow Y offset. |
| `shadows_color` | `0x000000ff` | Color of the shadow. |

Shadows are drawn around the window box, offset by `shadows_position_x/y`
and cut out where the window is, so translucent windows do not show their own
shadow. Their corners follow `border_radius`. `layer_shadows` applies to top
and overlay layers that do not reserve an exclusive zone (launchers,
notifications), not to panels. Fullscreen windows have no shadow.

```ini
# Example shadows configuration
shadows=1
layer_shadows=1
shadow_only_floating=1
shadows_size=12
shadows_blur=15
shadows_position_x=0
shadows_position_y=0
shadows_color=0x000000ff
```

---

## Opacity & Corner Radius

Control the transparency and roundness of your windows.

| Setting | Default | Description |
| :--- | :--- | :--- |
| `border_radius` | `0` | Window corner radius in pixels. |
| `no_radius_when_single` | `0` | Disable radius if only one window is visible. |
| `monocle_no_radius` | `0` | Disable radius for windows in the monocle layout (not in overview). |
| `focused_opacity` | `1.0` | Opacity for the active window (0.0 - 1.0). |
| `unfocused_opacity` | `1.0` | Opacity for inactive windows (0.0 - 1.0). |

```ini
# Window corner radius in pixels
border_radius=0

# Disable radius if only one window is visible
no_radius_when_single=0

# Disable radius in the monocle layout
monocle_no_radius=0

# Opacity for the active window (0.0 - 1.0)
focused_opacity=1.0

# Opacity for inactive windows
unfocused_opacity=1.0
```

Borders follow the radius. Fullscreen windows and windows with the
`no_radius` window rule are square. Windows are clipped to their monitor, so a
window that hangs off the edge of the screen (for example in the scroller
layout) keeps its rounded corners on the visible side. The same radius,
border, shadow and blur are drawn in both overviews (`toggleoverview` and the
workspace overview), scaled to the preview.

---

## Dim Overlay

Draws a translucent layer over the content of a window, so it can be shaded
without changing the opacity of the application itself. The layer never takes
pointer input: clicks and drags always go to the window below it. Its corners
follow `border_radius`, and it is resized together with the window, including
while windows are being animated.

Colors use the usual `0xRRGGBBAA` format, so the last two digits set the
transparency of the overlay.

| Setting | Default | Description |
| :--- | :--- | :--- |
| `dim_enable` | `0` | Enable the dim overlay on windows. |
| `dim_focused_color` | `0x00000000` | Dim color of the focused window. |
| `dim_unfocused_color` | `0x00000055` | Dim color of the unfocused windows. |

With just `dim_enable=1` the focused window stays untouched and the unfocused
windows are shaded with `0x55` (about a third) black.

```ini
dim_enable=1
dim_focused_color=0x00000000
dim_unfocused_color=0x0000004d
```
