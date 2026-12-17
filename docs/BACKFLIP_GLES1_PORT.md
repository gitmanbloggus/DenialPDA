# Motorola Backflip GLES1 demake port

Status: 2026-12-16. The target for the Backflip is **ARMv6 (ARM1136EJ-S,
soft-float, no NEON/VFP), 256 MB RAM, Adreno 130 fixed-function OpenGL ES
1.1, no KMS** (`docs/GLES1-UI.md` in cheip-os, `GLES1-UI.md` in the
backflip device folder). Full Denial (Rust/Smithay + Flutter/Impeller +
Wayland/DRM) cannot run on that hardware, and the earlier generic
`ARMv7_GLES2_PORT.md` research is not the Backflip path.

The existing WIP demake is `backflip/denial-home/glasshome.c` (single-file
GLES1 / raw fbdev home screen, `egl-a130` window surface, `stb_truetype`
text, hgl-glass meshes). This branch brings a snapshot of it into the fork
and ports the Denial shell behaviours that fit a 320x480 touch/fbdev device:

- `DesktopExecParser` and desktop-entry loading from
  `packages/denial_flutter_sdk/lib/src/launcher/`:
  quote/backslash splitting, `%f %F %u %U %d %D %n %N %i %c %k %v %m` field
  codes, `%%`, localized `Name`, `Type`, `Hidden`, `NoDisplay`, `Terminal`,
  `OnlyShowIn`/`NotShowIn`, `TryExec`, unescaping, alphabetical drawer order
  and direct `execvp` launch.
- Home paging and app drawer from `launcher/home_surface.dart`,
  `launcher/widgets/home_app_drawer.dart`, `launcher/widgets/page_dots.dart`:
  six-tile home pages, horizontal paging, page dots, swipe-up glass drawer,
  vertical scroll, drag-down to close, all 48-entry app catalog.
- Notification state, grouping and dismissal from
  `packages/denial_flutter_sdk/lib/src/models/desktop_notification.dart`,
  `state/desktop_notifications_state.dart`,
  `state/desktop_notification_reducer.dart`, plus
  `plugins/denial_desktop/lib/src/state/low_battery_notifications.dart`:
  newest-first history, per-app grouping, expandable `App · N` stacks,
  horizontal swipe dismissal, Clear all, same-day time labels, and battery
  alerts at the exact 20/15/10/5/1 thresholds (once per discharge, dismissed
  on charging).
- Mobile quick tiles and power menu from
  `widgets/shade/quick_settings_panel.dart`, `state/mobile_quick_tile_layout.dart`,
  `widgets/session/mobile_power_menu.dart`: Wi-Fi/Bluetooth rfkill toggles,
  flashlight LED toggle, dynamic labels, Lock / Restart Denial / Restart /
  Power off with second-tap confirmation, lock screen (blurred wallpaper,
  large clock/date, charging pill, swipe-up unlock) and a compact System
  sheet behind the control-centre gear (device/kernel/memory/battery/uptime;
  the real Settings app is a separate GPUI program outside this repo).
- Battery pill now reads bq27505 Charging/Discharging status.
- UTF-8 in the CPU text layer so Denial's localized strings (the `·` group
  header) render.

The live working tree on the phone is still
`/run/media/brewmasters/codestuff/htcdreamfulldriverdecomp/backflip/denial-home`
(updated alongside this repo). The binaries in its `out/` were rebuilt
(ARMv6 static `glasshome` / `glasshome-rawfb`, plus host preview binaries).
`rawfb_gl.c`'s software texture table was raised from 12 to 96 entries for
the larger app catalog.

## Build

```sh
cd backflip/denial-home
./build.sh                    # ARMv6 static out/glasshome and out/glasshome-rawfb
# host preview, if wanted:
gcc -O2 -D_GNU_SOURCE -I. glasshome.c host_egl.c -o out/glasshome-host -lEGL -lGL -lm -ldl
```

The build uses the `codestuff/blmobile/toolchain/prefix/gcc-13-musl-armv6`
compiler and the `adreno130-mesa` OSMesa library next to `backflip/` by
default (both paths can be overridden with `CROSS=` and `MESA=`).

## Logic checks

`backflip/test_denial_home.c` compiles `glasshome.c` with `main` renamed and
checks the ported Exec parser, notification history/grouping, low-battery
threshold tracker and UTF-8 decoder without rendering a frame:

```sh
cd backflip
gcc -O2 -D_GNU_SOURCE -I. test_denial_home.c denial-home/host_egl.c \
    -o /tmp/test_denial_home -lEGL -lGL -lm -ldl
/tmp/test_denial_home
```

Visual validation is left to the phone/user per the repository rules.

## Not ported (hardware/architecture limits)

Flutter/Impeller, Rust/Smithay Wayland compositor and KMS/DRM, shader-based
glass/blur, MPRIS/D-Bus notifications and media, real application windows and
recents, on-screen keyboard, and the external GPUI Settings/Welcome app remain
out of scope for the Adreno 130 fixed-function GLES1 target.
