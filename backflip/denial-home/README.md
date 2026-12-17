# glasshome — a Denial-style home screen for the Backflip

A small lookalike of Denial's home, not a port of Denial. It runs on the
Backflip's raw framebuffer through the mainline Adreno 130 driver
(`egl-a130` / `A130_POOL_PRESENT`); no KMS, no Wayland, no Flutter.

- Big light clock, date, charging pill, status bar.
- Right-edge volume pill, gesture bar.
- Glass app tiles built with the `hgl-glass` mesh method: the wallpaper
  texture is sampled with a normal-dependent offset on the bevel and an
  additive rim pass. No shaders (the a130 has none).
- The app grid is **data-driven from `.desktop` files** (`Name`, `Icon`,
  `Exec`; `NoDisplay`/`Hidden` skipped). No `.desktop` files means an
  **iconless** home, like Denial's default.
- Icons: PNG from the icon theme or `Icon=` path; SVG currently falls
  back to the built-in glyph/letter.
- Wallpaper: drop `wallpaper.png` here (cover-cropped to 320x480). Without
  it, a procedural dark glass wallpaper is used.

## Build

```sh
./build.sh            # -> out/glasshome
```

The Mesa a130 tree (`adreno130-mesa`) must be next to `backflip/`; set
`MESA=` to override. The output is a static soft-float ARMv6 binary.

## Run on the phone

Copy `glasshome`, `fonts/`, `ucode.bin` and (optionally) `applications/`
to a directory on the phone, then:

```sh
A130_UCODE=/root/denial-home/ucode.bin /root/denial-home/glasshome /root/denial-home &
```

`wallpaper.png` goes next to the binary. Demo `.desktop` entries live in
`applications/`; remove them to get the iconless home.

Note: the kernel `A130_POOL_PRESENT` ioctl currently returns `EINVAL`
on this image, so `egl-a130` falls back to its CPU copy to `fb0`. Still
rawfb, just slower; the glass redraws once a second.

## Files

- `glasshome.c` — the whole UI (clock, glass mesh, icons, `.desktop` scan).
- `stb_truetype.h` / `stb_image.h` — public-domain single-header libs.
- `fonts/` — DejaVu Sans (ExtraLight clock, UI, Mono for kitty).
- `applications/` — demo `.desktop` entries for the reference layout.

## Ported from Denial

This is still a C/GLES1 demake, not the Flutter/Rust compositor, but the
following Denial behaviour and code paths have been ported over:

- **Desktop entries and Exec** (`desktop_apps_repository.dart`,
  `desktop_exec_parser.dart`): localized `Name` fields, `Type`, `Hidden`,
  `NoDisplay`, `Terminal`, `OnlyShowIn`/`NotShowIn`, `TryExec`, unescaping,
  quote/backslash tokenizing, `%f %F %u %U %d %D %n %N %i %c %k %v %m` field
  codes, `%%` literal percent, and direct `execvp` launch.
- **Home and app drawer** (`home_surface.dart`, `home_app_drawer.dart`,
  `page_dots.dart`): paged home grid (swipe left/right), page dots, swipe up
  from home for the full-screen glass app drawer, alphabetical drawer sorting,
  vertical drawer scrolling and pull-down to close.
- **Notifications** (`desktop_notification.dart`,
  `desktop_notifications_state.dart`, `desktop_notification_reducer.dart`):
  newest-first history, per-app grouping (`App · N`), tap to expand/collapse a
  stack, swipe a card sideways to dismiss, Clear all, time labels (same-day
  clock, otherwise short date), and the shell-owned low-battery warnings from
  `low_battery_notifications.dart` with the exact `[20, 15, 10, 5, 1]`
  thresholds, once-per-discharge consumption, and charging rearm.
- **Control centre and system UI** (`quick_settings_panel.dart`,
  `mobile_quick_tile_layout.dart`, `mobile_power_menu.dart`,
  `mobile_ui_metrics.dart`): Wi-Fi/Bluetooth state through `/sys/class/rfkill`,
  real flashlight control through `/sys/class/leds/*flashlight*`, brightness
  and volume sliders, battery bar, and the Denial mobile power menu (Lock,
  Restart Denial, Restart, Power off; second tap confirms destructive actions).
- **Lock screen and System sheet**: swipe-up lock screen with the expanded
  clock/date/charging block; the control-centre gear opens a compact System
  summary (device, kernel, memory, battery, uptime) where upstream Denial
  would launch its separate GPUI Settings app.
- **Battery pill** now reflects the bq27505 Charging/Discharging state.

Still out of reach on the Adreno 130 (fixed-function GLES1, ARMv6 soft-float,
256 MB): Flutter/Impeller, Wayland/KMS, shader-based glass/blur, MPRIS/D-Bus
app notifications, real application windows/recents, the on-screen keyboard
and the GPUI Settings/Welcome app.

Debug hooks: `HOST_PANEL=notif|qc|drawer|power|info`, `A130_LOCK=1`,
`A130_TAP=x,y`, `A130_SWIPE=q|n`, `A130_SNAP=path`.
The build script's default cross prefix is now the `codestuff` toolchain path.
