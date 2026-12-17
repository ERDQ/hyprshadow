# hyprshadow

Layered ("smooth") window shadows for [Hyprland](https://hyprland.org/).

Hyprland's own drop shadow is a single soft layer. A real shadow is dark and tight right under the window and fades into a
long soft tail. Like [layered CSS box shadows](https://tobiasahlin.com/blog/layered-smooth-box-shadows/), hyprshadow draws
several layers with growing spread and the same low alpha, so they add up to a dark core and a soft tail.

- The outermost layer is exactly Hyprland's configured shadow box (`decoration.shadow.range / offset / scale`), so
  Hyprland's damage tracking still covers every layer.
- Colors (active / inactive, focus fade) come from `decoration.shadow.color` / `color_inactive`.
- `no_overlap`: a window's shadow is not drawn over other windows, so focus does not make a window look raised.
- `bright_boost`: a shadow darkens a bright background more than a dark one, keeping its hue and texture.
- The window cutout follows Hyprland's rounded-corner antialiasing curve, so no bright seam shows at the corners.

> [!NOTE]
> **This plugin was written with AI (Claude, by Anthropic)** and tested by hand on one machine (Hyprland 0.57, NVIDIA).

## Requirements

A Hyprland with the accessor API (`Render::GL::gl()`, `Render::renderer()`): `hyprland-git` from December 2026 (r440) or
later. Older versions do not build it. The plugin hooks `CHyprDropShadowDecoration::render`; it refuses to load (with a
notification) if the headers do not match the running Hyprland or the function is not found.

## Install

hyprpm:

```sh
hyprpm add https://github.com/ERDQ/hyprshadow
hyprpm enable hyprshadow
```

By hand:

```sh
make
hyprctl plugin load "$PWD/hyprshadow.so"
```

Rebuild after every Hyprland update (`make clean && make`).

## Options

Hyprland's shadow has to be on (`decoration.shadow.enabled = true`); its `range`, `offset`, `render_power` and colors are used.

| Option | Type | Default | Description |
|---|---|---|---|
| `plugin:hyprshadow:enabled` | bool | `true` | Layered shadows (off = Hyprland's single layer) |
| `plugin:hyprshadow:layers` | float | `6` | Number of layers, 2..10 |
| `plugin:hyprshadow:curve` | float | `2` | Easing exponent of the layers' spread / offset: 1 linear, 2 quadratic, 3 cubic |
| `plugin:hyprshadow:strength` | float | `3` | Total darkness, multiplier on the shadow color's alpha |
| `plugin:hyprshadow:min_range` | float | `2` | Spread of the innermost (contact) layer, logical px |
| `plugin:hyprshadow:no_overlap` | bool | `true` | Keep shadows off other windows |
| `plugin:hyprshadow:floating_no_overlap` | bool | `true` | `no_overlap` between floating windows too |
| `plugin:hyprshadow:corner_soft` | float | `1.5` | Half-width of the windows' antialiased corner edge, logical px (with [hyprglass](https://github.com/ERDQ/hyprglass) `edge_aa`: half of it) |
| `plugin:hyprshadow:bright_boost` | float | `0.9` | How much more the shadow darkens a bright background, 0..0.95; 0 = plain shadow |

Lua config example (set the values only when the plugin is loaded, otherwise Hyprland reports unknown keys):

```lua
if hl.get_config("plugin:hyprshadow:strength") ~= nil then
    hl.config({ plugin = { hyprshadow = { strength = 1.0, curve = 0.6, bright_boost = 0.9 } } })
end
```

## License

MIT
