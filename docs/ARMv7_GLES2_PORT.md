# ARMv7 + OpenGL ES 2.0 port

Status: **feasibility and groundwork**, branch `armv7-gles2`, 2026-12-16.
This document records what is already possible in the source and what must be
changed before Denial can run on a 32-bit ARM Linux device whose GPU exposes
only OpenGL ES 2.0 / EGL (for example Mali-400 with Mesa lima, or another
GLES2-only embedded GPU). It assumes a DRM/KMS + EGL/GLES2 Linux system with no
Vulkan, and a mobile/touch profile (`DENIAL_SHELL_PROFILE=mobile`).

## Verdict

**Yes, it is achievable, but it is a port rather than a build flag.** Three
independent things have to line up:

1. A 32-bit ARM (`linux-arm`) Denial Flutter engine using Impeller's
   OpenGL ES 2.0 path.
2. A Flutter AOT shell (`libapp.so`) and tool metadata for `linux-arm`, which
   upstream Flutter's desktop tooling does not currently enumerate.
3. A GLES2 path through Denial's own compositor GL code; Smithay already has
   substantial GLES2 support, but Denial's blit, rotation, native-window and
   colour features contain explicit GLES3 code and shaders.

The encouraging part is that the hardest-looking piece, Flutter's renderer,
is already GLES2-capable in the locked engine fork. The work is mostly
32-bit build plumbing and replacing Denial's small set of GLES3-only consumer
paths, plus testing on real GLES2 hardware.

## Target assumptions

- CPU: ARMv7-A hard-float (Cortex-A9/A7-class, NEON/VFPv3). Default Rust
  target here is `armv7-unknown-linux-gnueabihf`. An Alpine/musl userspace
  needs `armv7-unknown-linux-musleabihf` and a musl sysroot instead; choose the
  toolchain and sysroot to match the target root filesystem.
- GPU/API: OpenGL ES 2.0 through EGL and GBM/DRM. No Vulkan, so Stagecraft's
  Vulkan composer is unavailable; `DENIAL_NO_VULKAN=1` (or the automatic
  fallback when Vulkan cannot open the device) keeps the session on GLES.
- Display: single internal panel is the primary bring-up target. Multi-output,
  HDR, 10-bit colour, and cross-GPU scene transfer are out of scope for the
  first boot.
- No Xwayland initially: build with `DENIAL_PC_XWAYLAND=0`
  (`--no-default-features --features flutter`) to reduce the dependency and
  binary surface on a 32-bit device.

## Groundwork already on `armv7-gles2`

- `tools/lib/denial-architecture.sh`: recognises `armv7` (`armv7l`, `armv7a`,
  `armhf`, `arm32`, `arm`), maps it to Flutter's `arm`/`linux-arm` names,
  cross-build target `armv7-unknown-linux-gnueabihf`, an
  `DENIAL_ARM32_SYSROOT` cross configuration, and ELF `e_machine == 40`.
- `tools/test-denial-architecture`: covers native/cross mappings for
  `armv7`, including rejecting armv7-hosted cross builds (only x86-64 hosts
  are supported for cross builds, matching the existing aarch64 rule).
- `compositor/kms/src/egl_context.rs`: context creation now tries GLES 3.2,
  3.0, and finally 2.0, for both the root and shared contexts. A GLES2
  context alone is not enough for the current compositor --- see the port
  checklist below --- but it removes the first hard failure.
- The GitHub fork lives at `gitmanbloggus/DenialPDA`, forked from
  `denialwm/denial`; this branch is local-only until reviewed/pushed.

## 1. Flutter engine (locked fork `denialwm/flutter`, `denial/3.47.5`)

`prebuilt/flutter-engine/SOURCE_LOCK.json` pins Flutter
`9ce0c93a1acd6f7faae154837b3a5be8c63a73e1` (branch `denial/3.47.5`,
upstream base `6a19cca56475dbfba1478ee68d7bd0c2ef891da1`), with upstream Skia
`8df24be6...`. The Denial engine is a **Slimpeller** build: Impeller is the
only renderer; Skia Ganesh and Graphite are disabled.

### Already present: Impeller GLES2 is real

The locked Flutter fork already contains a GLES2 Impeller path; this is not a
from-scratch renderer port:

- `engine/src/flutter/shell/platform/embedder/embedder_surface_gl_impeller.cc`
  chooses the `impeller_*_shaders_gles` bundles instead of the `_gles3`
  bundles when `gl->GetDescription()->GetGlVersion()` is below 3.0.
- `engine/src/flutter/impeller/renderer/backend/gles/context_gles.cc` returns
  `RuntimeStageBackend::kOpenGLES` below GLES 3.0 and `kOpenGLES3` otherwise.
- `impeller/compiler/` and `impeller/renderer/backend/gles/` contain GLES2
  shader generation/selection, GLES2 fallbacks for texture storage, vertex
  attribute divisors (`GL_EXT_instanced_arrays`), implicit-MSAA handling,
  format capability checks, and mock tests instantiated with
  `"OpenGL ES 2.0"` (for example `capabilities_gles.cc`,
  `blit_command_gles.cc`, `render_pass_gles_unittests.cc`).
- `impeller/renderer/backend/gles/proc_table_gles.*` loads the GLES3 entry
  points only on a GLES3 context, so loading a GLES2 proc table is supported.

What still has to be checked in the Denial-specific fork changes is whether
its custom FBO wrapping, external-texture presentation, texture-damage and
`DenialFlutterEngine*` hooks avoid GLES3-only calls and shader features. The
custom `window_surface`, `backdrop_surface` and glass shaders are compiled for
both `kOpenGLES` and `kOpenGLES3`; add a GLES2 renderer smoke test on the host
with Mesa llvmpipe before touching device hardware.

### Engine build gaps for `linux-arm`

- `engine/src/flutter/tools/gn` accepts `--linux --linux-cpu=arm`, and
  `build/toolchain/linux/BUILD.gn` defines `clang_arm`/`arm` toolchains, but:
  - Linux `arm` is treated as a cross build, not a host build; `DEPS` only
    provisions prebuilt Dart SDKs for `linux-x64` and `linux-arm64`, and
    `can_use_prebuilt_dart()` only knows those two. Either populate an
    equivalent prebuilt Dart SDK for `linux-arm` or let the engine build Dart
    from source (`--no-prebuilt-dart-sdk`), which requires the Dart source
    from `gclient sync`.
  - `engine/src/flutter/common/config.gni` notes that full Flutter engine
    *artifacts* are not built for 32-bit ARM (upstream
    flutter/flutter#74322). Denial only needs the raw
    `libflutter_engine.so` embedder library plus the target-side AOT tools
    (`clang_x64/gen_snapshot`, `impellerc`, `icudtl.dat`,
    `flutter_patched_sdk`, headers and the const/font tools used by
    `prepare_app_build`), not the GTK desktop artifacts. Verify whether
    `flutter_build_engine_artifacts=false` or a targeted Ninja build avoids
    that limitation.
  - A cross `linux-arm` build needs an ARMv7 hard-float sysroot and a target
    compiler. The GN options `--target-sysroot`, `--target-toolchain` and
    `--target-triple` exist; alternatively add
    `--target=arm-linux-gnueabihf` and explicit
    `-march=armv7-a -mfloat-abi=hard -mfpu=neon` handling to the
    non-Android `clang_arm` configuration. Buildtools clang is x86-64 hosted
    and can emit ARM.
  - `libflutter_engine.so` links Fontconfig (matching the locked desktop
    engine); the target sysroot needs Fontconfig development files, plus
    whatever libc/libstdc++ runtime the chosen rootfs provides.
  - Engine source changes must live in a Flutter fork (Denial's workflow:
    forks carry commits, `SOURCE_LOCK.json` names them). The local engine
    workflow accepts `DENIAL_FLUTTER_SOURCE_ROOT`; release tooling verifies
    the lock's repository URL and revision.
- Add a `prebuilt/flutter-engine/linux-arm-release/` metadata directory
  (`args.gn`, checksum, `BUILD_INFO.md`) and teach the permission/manifest
  refresh tools about the new architecture. `refresh-denial-engine-manifests`
  currently knows `manifest.json` (x86_64) and `manifest.aarch64.json`.

Relevant comparison files:
`engine/src/flutter/tools/gn` (target dirs, `is_host_build`,
`can_use_prebuilt_dart`, `GN_ENGINE_ARGS`), `engine/src/build/config/arm.gni`,
`engine/src/build/config/compiler/BUILD.gn`,
`engine/src/flutter/common/config.gni`,
`engine/src/flutter/shell/platform/embedder/BUILD.gn`.

## 2. Flutter tool and Dart AOT for `linux-arm`

Flutter's `flutter_tools` enum currently has only `linux_x64`, `linux_arm64`
and `linux_riscv64`; there is no `linux_arm`. Denial's shell build runs
`flutter assemble ... -dTargetPlatform=linux-arm ... release_bundle_linux-arm_assets`,
so the tool must learn the platform.

- Patch the Flutter fork's `packages/flutter_tools/lib/src/`:
  - add `linux_arm('linux-arm')` to `TargetPlatform` in `build_info.dart`,
    `fromName`, `osName`, `simpleName`, and all exhaustive switches;
  - add `TargetPlatform.linux_arm` alongside `linux_arm64`/`linux_riscv64` in
    `artifacts.dart`, `base/build.dart` (`_isValidAotPlatform`),
    `build_system/targets/common.dart`, `build_system/tools/shader_compiler.dart`,
    `commands/assemble.dart` (`*BundleLinuxAssets`),
    `android_device.dart`, `resident_runner.dart`, native-assets targets,
    `flutter_application_package.dart`, etc. There are about 35 references
    matching the `linux_riscv64` pattern; this is mostly mechanical.
  - map Linux host platform/ABI entries in `base/os.dart` and
    `artifacts.dart` if the tool itself is also built/run on the device.
- AOT: `flutter_tools`' `AOTSnapshotter` invokes the target engine output's
  host-run `clang_x64/gen_snapshot`. The engine GN build must produce that
  helper for `dart_target_arch=arm` (the same mechanism Denial's aarch64
  cross build uses, via `prepare_cross_view`). Confirm `gen_snapshot` emits an
  ARM EABI5 hard-float `app.so`; if Dart rejects `linux/arm` as an AOT target,
  patch `base/build.dart`/Dart VM target handling or use the existing Android
  ARM toolchain as a temporary diagnostic (not a shipping substitute, because
  dynamic dependencies/ABI differ).
- Rebuild the Flutter tool snapshot (`prebuilt/flutter-tools/3.47.5/...`)
  from the patched fork and update Denial's metadata/checksums.

The Dart shell's own Dart code is architecture-neutral; there are no
`dart_shell` shader files in this checkout to rebuild separately.

## 3. Denial build tooling and sysroot

Completed on this branch:

- `tools/lib/denial-architecture.sh` and
  `tools/test-denial-architecture` (armv7 mapping, Rust target, ELF machine).
- `compositor/kms/src/egl_context.rs` (GLES 3.2 -> 3.0 -> 2.0 fallback).

Remaining integration:

- `tools/denial-flutter-engine`: add `linux-arm` to the cross-build GN args
  (`--target-sysroot`, target toolchain/triple, `--arm-float-abi=hard`),
  engine artifact names (`denial_linux_arm_release`), and metadata staging.
  `prepare_cross_view` and `prepare_app_build` are already written around
  `clang_$host/gen_snapshot` and work with an arbitrary Flutter arch name once
  the engine outputs exist.
- `DENIAL_TARGET_ARCH=armv7` uses `DENIAL_ARM32_SYSROOT` in
  `denial_cross_configure_rust` (expects a root with
  `usr/lib/pkgconfig`; set `PKG_CONFIG_ALLOW_CROSS=1` as the function does).
  The sysroot must match the device's libc. A glibc root (Arch Linux ARM
  armv7h, Debian armhf) pairs with `armv7-unknown-linux-gnueabihf`; an Alpine
  armv7 root pairs with `armv7-unknown-linux-musleabihf` and requires changing
  the Rust target and compiler prefix (currently defaults to
  `arm-linux-gnueabihf-`).
- `tools/denial-pc`: bundle path already resolves to `linux/arm`, but
  `flutter assemble` needs the patched Flutter tool; `DENIAL_PC_XWAYLAND=0`
  should be the default recommendation for the first device build. Check
  `tools/denial-settings` separately (see section 5).
- Cargo: run `cargo check --target armv7-unknown-linux-gnueabihf --no-default-features --features flutter --bin deniald`
  once the target/sysroot are set up. The workspace has no obvious forced
  64-bit dependencies, but Vulkan bindings (`ash`, `denial-stagecraft`) and
  32-bit pointer-width casts still need a real compile pass. `denial-portal`
  is a separate binary; build it when the portal is needed.

## 4. Compositor GLES2 checklist

Smithay is pinned at `24647fc8d00131eb7f388efed26e35ea316b0018`. Its
`backend/renderer/gles` implementation already detects `GLES_2_0` and has
ES 100 shaders and GLES2 branches. Requirements/limits relevant here:

- Requires `GL_EXT_texture_format_BGRA8888` and, below GLES3,
  `GL_EXT_unpack_subimage` (`with_capabilities` rejects otherwise).
- `Capability::Instancing` needs `GL_EXT_instanced_arrays` +
  `GL_EXT_draw_instanced`, otherwise it falls back to batched expanded
  triangles.
- `Capability::Renderbuffer` needs `GL_OES_rgb8_rgba8` on GLES2.
- `Capability::Blit`, `_10Bit` and `Fencing` are GLES3-only; `ExportFence` is
  available through `GL_OES_EGL_sync`. Without `Fencing`, shared SMS/shm
  imports may call `glFinish()` to synchronise.
- Denial's root `GlesRenderer::new` picks supported capabilities; the
  renderer is used for smithay frame blanking/initial clear and Wayland
  frontend rendering, while Denial's own handler executes raw GLES.

Denial-specific GLES3-only sites found by inspection (none of these are
handled by the Smithay fallback):

| File | Current GLES3 dependency | Needed GLES2 work |
| --- | --- | --- |
| `compositor/kms/src/egl_context.rs` | Only requests 3.2 then 3.0 | 2.0 fallback added on this branch. |
| `compositor/kms/src/kms_state.rs` | `SCANOUT_FOURCCS` prefers `Xrgb2101010`; HDR uses `Abgr16161616f` | Restrict scanout/scene pools to `Xrgb8888` (RGBA8) when the EGL/GLES context is ES2; disable HDR/half-float scenes. Pass a "no 10-bit" capability into pool allocation. |
| `compositor/src/bin/deniald/flutter_runtime/renderer/gl.rs` | `#version 300 es` scanout shader uses `gl_VertexID`, `texture()`, `textureSize()`, `sampler3D`, `layout(location) out`; binds `DRAW_FRAMEBUFFER`/queries `DRAW_FRAMEBUFFER_BINDING`; queries `TEXTURE_BINDING_3D`; `gl::TEXTURE_3D` look upload/use | Generate a `#version 100` variant on GLES2: fullscreen vertex attribute (client-side array or VBO), `texture2D`, `gl_FragColor`; use `GL_FRAMEBUFFER`/`GL_FRAMEBUFFER_BINDING`; omit the 3D look LUT path (or require `GL_OES_texture_3D` and test); external sampler uses `GL_OES_EGL_image_external` with `samplerExternalOES`; add attribute enable/disable/location loading to `GlApi`; preserve/restore the new state in `copy_to_scanout_inner`. |
| `compositor/src/bin/deniald/flutter_runtime/renderer/handler/rotation.rs` | `#version 300 es` rotation shader (`gl_VertexID`, `textureLod`, `out`); `DRAW_FRAMEBUFFER`; `RGBA16F`/`RGB10_A2` format pairs | ES2 shader variant with attribute fullscreen geometry and `texture2D`; `GL_FRAMEBUFFER`; only `RGBA8` on ES2; FBO status checks through GLES2-safe enums; keep the existing path for GLES3. |
| `compositor/src/bin/deniald/flutter_runtime/renderer/native_window_gl.rs` | Uses GLES3 sampler objects (`glGenSamplers`, `glBindSampler`, `glSamplerParameteri`, `glGetIntegerv(GL_SAMPLER_BINDING)`), `glClearBufferfv`, `gl_VertexID` pair indexing; loads all symbols unconditionally | Add an ES2 implementation: texture parameters on the client texture instead of sampler objects, `glClearColor`+`glClear`, CPU/normal vertex attributes instead of `gl_VertexID` (or skip this native-window GLES pass on ES2 and use the existing merged-image path); only load GLES3 symbols when available; restore state. |
| `compositor/src/bin/deniald/flutter_runtime/renderer/handler.rs` | `GL_DEPTH24_STENCIL8` renderbuffer; `GL_SAMPLES` and `STENCIL_BITS` queries; `DRAW_FRAMEBUFFER*`; `RGBA16F`/`RGB10_A2`; scanout FBO format | Require/check `GL_OES_packed_depth_stencil`/`GL_EXT_packed_depth_stencil` on ES2 (same 0x88F0 format, extension entry points/format), skip `GL_SAMPLES` query on ES2 (treat as 0), use `GL_FRAMEBUFFER` bindings, force `RGBA8`; disable offscreen 10-bit/HDR paths. |
| `compositor/src/bin/deniald/flutter_runtime/renderer/handler/open_gl.rs`, `texture.rs` | External-texture path and client format choices assume the EGL format set; `TEXTURE_EXTERNAL_OES` sampler path | Check `GL_OES_EGL_image_external`; prefer regular 2D textures where Mesa/lima accepts DMA-BUF as render formats; otherwise add the ES2 external sampler variant; limit advertised client formats to ES2-importable 8-bit formats (XRGB8888/ARGB8888/SHM equivalents). |
| `compositor/src/bin/deniald/flutter_runtime/renderer/handler/scene_composer.rs` | Stagecraft Vulkan is the normal composer; fallback exists | No Vulkan on Mali-400: set `DENIAL_NO_VULKAN=1` or rely on the existing "Stagecraft unavailable; composing with GLES" fallback. Verify `requested()` false and all Stagecraft-only paths are skipped. |
| `compositor/stagecraft/src/gl_api.rs` | `GlApi::load()` resolves `glTexImage3D` unconditionally | Make `tex_image_3d` optional (or fail only when a look LUT is requested); `create_look_texture` should degrade gracefully on ES2. |
| `compositor/kms/src/gpu_transfer/mod.rs` | Destination worker requires GLES3 (`GenVertexArrays`, ES3 shader, shader colours) and EGL native fences | Confirm single-GPU sessions never start the destination worker; add an explicit GLES2/config guard and disable `enable_scene_transfer` on ES2 so cross-device transfer is not advertised. |
| `compositor/src/bin/denial_glass_benchmark.rs` | GLES3 formats/enums in benchmark | Not part of `deniald`; exclude or port later. |

Also audit `compositor/src/bin/deniald.rs` / `startup.rs` for the GLES version
capability flag that must be threaded into the pool allocator and handler,
and make sure `GlesRenderer::new` runs against the ES2 root context (it should
select its GLES2 capabilities automatically). `deniald`'s startup creates the
root `EGLContext` before allocating output pools in `startup.rs`; detect the
actual GL version once the context is current and reuse that answer rather
than probing twice.

## 5. Shell, settings and platform features

- Shell Dart code is Flutter UI over Impeller; no architecture-specific
  binary data is expected. The mobile shell is selected with
  `DENIAL_SHELL_PROFILE=mobile`; effects such as glass/frost/blur are GPU fill
  heavy on Mali-400-class hardware and should be profiled (and possibly
  simplified) after first boot rather than before bring-up.
- Settings and Welcome are **not in this repository**: they are the GPUI
  application from `denial-apps` (see `settings/SOURCE_LOCK.json` and
  `settings/README.md`), built by `tools/denial-settings`. GPUI/wgpu needs a
  GPU backend that may require Vulkan or desktop GL 3.x/GLES 3.x; do not make
  it a gate for first boot. Port or substitute it as a separate workstream;
  the Flutter shell can run without the Settings binary for diagnostics.
- Xwayland, portals, polkit, audio/network tiles and phone hardware services
  are optional at first boot. Missing device services are designed to hide
  automatically in Denial; keep Xwayland off initially.

## 6. Suggested bring-up order

1. **Host ES2 proof (no device):** run a small EGL surfaceless Mesa llvmpipe
   ES2 context test (or the compositor's unit test with
   `EGL_PLATFORM=surfaceless LIBGL_ALWAYS_SOFTWARE=1`) and compile the ES2
   shader variants from `gl.rs`, `rotation.rs`, `native_window_gl.rs`. Verify
   `GlApi::load` on an ES2 context and `GlesRenderer::new` capabilities.
2. **Engine:** provision the ARMv7 sysroot/Rust target, patch the Flutter
   fork's GN/Dart-prebuild setup if needed, build `libflutter_engine.so`,
   `clang_x64/gen_snapshot`, `impellerc`, `flutter_patched_sdk` and
   `icudtl.dat`; check `file`/`readelf -A` (ARM EABI5 hard-float) and run the
   embedder ABI/smoke checks on hardware or qemu-user if available.
3. **Compositor:** apply the section 4 changes, cross-build the Rust crates
   for `armv7-unknown-linux-gnueabihf`, check `deniald --help`/startup logs on
   the device with `DENIAL_NO_VULKAN=1`, and confirm GL version/extensions.
4. **Shell:** patch `flutter_tools` for `linux_arm`, assemble `libapp.so` with
   the target `gen_snapshot`, verify ARM ELF, and start a mobile-profile
   session. Validate touch, keyboard, rotation, Wayland SHM/DMA-BUF clients,
   and memory/perf.
5. **Optional follow-ups:** Settings/Welcome port, app looks/colour grading,
   HDR/10-bit, Stagecraft-equivalent GLES composition, plugin ecosystem.

## Open decisions before implementation proceeds

- Exact target device, userspace and libc (the existing notes in this
  workspace include ARMv7 Exynos/Mali-400 Linux hardware running Alpine armv7
  and Android-based systems; glibc vs musl changes the Rust target, sysroot
  and engine link strategy).
- Whether the engine fork changes should go into a new public Flutter fork
  (required for Denial's release lock workflow) and whether `SOURCE_LOCK.json`
  should gain a separate ARMv7 engine pin.
- Whether the first milestone needs the Settings app, or only the compositor +
  Flutter shell.

## Reference files

- Engine GLES2 evidence: `engine/src/flutter/shell/platform/embedder/embedder_surface_gl_impeller.cc`,
  `engine/src/flutter/impeller/renderer/backend/gles/capabilities_gles.cc`,
  `context_gles.cc`, `proc_table_gles.cc`, `blit_command_gles.cc`,
  `engine/src/flutter/impeller/compiler/reflector.cc`.
- Engine build: `engine/src/flutter/tools/gn`, `engine/src/build/config/arm.gni`,
  `engine/src/flutter/common/config.gni`, root `DEPS`.
- Flutter tool: `packages/flutter_tools/lib/src/build_info.dart`,
  `artifacts.dart`, `base/build.dart`, `build_system/targets/linux.dart`,
  `commands/assemble.dart`.
- Smithay GLES2: `smithay/src/backend/renderer/gles/mod.rs`
  (`supported_capabilities`, `with_capabilities`, `import_shm_buffer`),
  `version.rs`, `shaders/implicit/*`.
- Denial compositor: `compositor/kms/src/egl_context.rs`,
  `compositor/src/bin/deniald/flutter_runtime/renderer/{gl.rs,native_window_gl.rs}`,
  `.../handler/{rotation.rs,handler.rs,open_gl.rs}`,
  `compositor/stagecraft/src/gl_api.rs`,
  `compositor/kms/src/kms_state.rs`,
  `compositor/kms/src/gpu_transfer/mod.rs`.
