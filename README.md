# find-my-mouse

A tiny PowerToys-style **Find My Mouse** for Linux: dim the whole screen and put
a bright spotlight around the pointer so you can find the cursor instantly.

Works natively on **Wayland** (`wlr-layer-shell`) and on **X11**, from one
~55 KB binary with no runtime dependencies beyond libwayland / libX11.

```
find-my-mouse                  # spotlight where the pointer is
find-my-mouse --follow         # spotlight follows the pointer until click/key
find-my-mouse --pi 0.36        # four-pointed starburst instead of a circle
find-my-mouse --reach 200      # bigger spotlight (radius in px)
```

Dismiss with a click, any key, or by moving the pointer.

## How it works

Nothing is captured and no screenshot is taken. The program maps a real
full-screen, always-on-top surface whose per-pixel alpha is computed once from
the falloff formula, and lets the compositor blend it over the **live** desktop.
Video, scrolling and animations keep running underneath; the overlay costs
nothing while idle.

The overlay's see-through (transmittance) profile is

```
v(x,y) = b + (1 - b) * exp( -( ((|x-px|^pi + |y-py|^pi) / s) ^ (p/pi) ) )
```

so the desktop shows through 100 % under the pointer and drops to `b` far away.
The overlay is black with alpha `1 - v`, plus an optional small white dot.

* `pi = 2` → `|dx|² + |dy|²`, a circular spotlight.
* `pi < 1` → the level sets become a **starburst**; `pi = 0.36` gives a
  four-pointed astroid with spikes along the axes.
* Spotlight reach along the axes is `s^(1/pi)`; `--reach R` sets that radius
  directly (`s = R^pi`), so the size stays the same for any `pi`.

Defaults: `p = 14`, `b = 0.4`, radius 141 px (`s = 20000` at `pi = 2`).

### Backends

| | Wayland | X11 |
|---|---|---|
| Surface | `zwlr_layer_shell_v1`, layer `overlay`, anchored to all four edges | override-redirect ARGB window, `_NET_WM_WINDOW_TYPE_DOCK` |
| Pixels | `wl_shm` ARGB8888, premultiplied alpha | 32-bit ARGB visual, straight alpha |
| Pointer | the surface's own `wl_pointer` enter/motion events (it is the topmost thing on screen, so the pointer is already inside it when it maps) | `XQueryPointer` |
| No compositor | — | falls back to an opaque window with an `XShape` hole |

The backend is picked at runtime: `$WAYLAND_DISPLAY` set → Wayland, otherwise
X11. `--x11` forces the X11 path.

## Build

```sh
sudo apt install build-essential libwayland-dev libx11-dev libxext-dev
make
make install          # -> ~/.local/bin/find-my-mouse (PREFIX=... to change)
```

`wayland-scanner` (from `libwayland-bin`, pulled in by `libwayland-dev`)
regenerates the protocol bindings from the XML files vendored here, so the
repository contains no generated code.

## Options

```
-p, --exponent P   falloff exponent                  (default 14)
-i, --pi EI        inner exponent on |dx|,|dy|       (default 2 = circular)
-s, --scale S      scale; axis reach = s^(1/pi)      (default: reach 141 px)
-r, --reach R      spotlight radius in px, s = R^pi  (default 141)
-b, --floor B      visibility far from the pointer   (default 0.4)
-f, --follow       spotlight follows the pointer until click/key
-t, --threshold N  dismiss when pointer moves > N px (default 10, 0 = off)
-c, --center       spotlight at screen center instead of the pointer
    --pos X,Y      spotlight at a fixed position
    --dot R        white dot radius at the pointer   (default 3, 0 = off)
    --delay MS     wait MS milliseconds before showing
    --no-fade      skip fade in/out
    --no-grab      Wayland: don't take keyboard focus (click dismisses only)
    --x11          force the X11 backend
-d, --display D    X11 display                       (default $DISPLAY)
-q, --quiet        be silent
-h, --help         this help
```

Set `FMM_DEBUG=1` to trace Wayland events and draw calls on stderr.

## Activation

Bind `find-my-mouse` to a key in your desktop's keyboard settings — e.g. in
XFCE: *Settings → Keyboard → Application Shortcuts*. PowerToys' "shake the
mouse" gesture is not implemented; `--follow` gives a similar
find-it-by-moving effect.

## Notes and limits

* The Wayland backend needs a compositor that implements `wlr-layer-shell`:
  wlroots-based ones (sway, Hyprland, labwc, river, Wayfire, …), KDE Plasma,
  and Xfce 4.20+. GNOME/Mutter does not support it; there the X11 path (via
  XWayland) is all that is available, and a global overlay is not possible.
* While the overlay is up it holds exclusive keyboard focus on Wayland so that
  any key can dismiss it. Use `--no-grab` if you dislike that.
* Spotlight parameters are in physical pixels and are not scaled on HiDPI
  outputs.

## wlshot

`make wlshot` builds a ~150-line `zwlr_screencopy` screenshot tool that writes
a PPM. It was written to verify the overlay on a compositor without `grim`,
and is handy for checking what is actually on screen.

## License

MIT — see [LICENSE](LICENSE).
