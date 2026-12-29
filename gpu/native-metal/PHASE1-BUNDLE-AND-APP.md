# NativeMetal on iDroid: driver bundle build and app staging (iOS + macOS)

2026-12-29. Companion to `PHASE1-INTERFACE-MAP.md` (§8 first cut in ikernel) and
`PHASE0.md`. This covers the two pieces that were missing there: making
`NativeAdrenoMetal.bundle` for the iOS and macOS guests, and letting the Android app
stage it and boot ikernel with `--gpu-kgsl`.

## 1. Building the bundle (`scripts/build-native-metal-bundle.sh`, runs on a Mac)

Needs: macOS with Xcode (`xcrun clang/clang++` for the iOS 27 / macOS 27 SDKs, `lipo`,
`codesign`), a checkout of `UniXNU/NativeMetal`, Rust with the arm64e targets.

```sh
# in the iDroid tree, on the Mac:
NM_SRC=/path/to/NativeMetal scripts/build-native-metal-bundle.sh ios macos
# optional: link the AIR -> NIR -> IR3 compiler (needs the pinned Mesa 85fda3b36405
# source and a macOS build of it, the same pair air-to-nir's own tests use):
NM_SRC=... NM_MESA_SRC=.../mesa NM_MESA_BUILD=.../mesa-build \
  scripts/build-native-metal-bundle.sh ios macos
```

What it does per variant (modeled on NativeMetal's `tools/run_objc_tests.py` and
`cpp/air-to-nir/tools/check_arm64e_vm.py`):

* Rust: `cargo build -p native-metal-v2-ffi --release --target <arch triple>` →
  `libnative_metal_v2_ffi.a` (metal-plan + backend-xnu-adreno + C ABI).
  Targets: `arm64e-apple-ios` (iOS bundle), `arm64e-apple-darwin` + `aarch64-apple-darwin`
  (macOS universal). arm64e are tier-3 Rust targets; if the toolchain lacks them the
  script stops with the target name.
* C++: `cpp/pm4-a740/src/*.cpp` (PM4 emitter) and, with `NM_MESA_*`, the seven
  `cpp/air-to-nir/src/*.cpp` files with Mesa include paths and Mesa's static archives
  (`libnir.a`, `libfreedreno_ir3.a`, `libir3encode/decode.a`, …). Without Mesa the
  bundle is built `-DNM_V2_NO_AIR_COMPILER=1`: device objects and Metal plumbing work,
  shader compilation does not.
* ObjC++/C: `objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm` (`-fobjc-arc`,
  `TARGET_OS_OSX`/`TARGET_OS_IPHONE` branches in the same file) and `RustPacBoundary.c`.
* Link: `clang++ -bundle -Wl,-undefined,dynamic_lookup -framework Metal -framework
  Foundation -framework IOKit -framework IOSurface -framework OSLog`; for macOS also
  `-F gpu/bundle/compat -framework IOGPU` (iDroid's link stub for the private
  `IOGPU.framework` that `NativeAdrenoMetalDevice : IOGPUMetalDevice` needs).
* Layout and outputs:
  - `build/gpu/native-metal/bundle-ios/NativeAdrenoMetal.bundle/{Info.plist, NativeAdrenoMetal}`
    (flat, arm64e, `NSPrincipalClass=NativeAdrenoMetalDevice`, `DTPlatformName=iphoneos`,
    min 27.0) + `bundle-ios/NativeAdrenoMetal.publish`.
  - `build/gpu/native-metal/bundle-mac/NativeAdrenoMetal.bundle/Contents/{Info.plist,MacOS/NativeAdrenoMetal}`
    (arm64e + arm64 `lipo`, `DTPlatformName=macosx`) + `bundle-mac/NativeAdrenoMetal.publish`.
  - ad-hoc `codesign -s -` on the bundle.

Not yet verified: the script has never run (no macOS/Xcode on the device side). The two
things I would expect to need a nudge on first run are the arm64e Rust staticlib
(tier-3 target / nightly `-Z build-std` availability) and the exact `-F/-framework IOGPU`
link form against iDroid's stub. `build/gpu/native-metal` is ignored by `build-apk.sh`
unless those directories exist, so a missing build changes nothing.

## 2. Packing and app-side staging

* `scripts/build-apk.sh`: packs `assets/gpu-native-metal/` and
  `assets/gpu-native-metal-mac/` into the APK whenever the two bundle directories exist,
  **independently of `gpu-host`** (the NativeMetal path does not need `libgpuhost.so`).
* `app/src/dev/idroid/panel/Gpu.java`: `start()` checks for a file `gpu-native-metal`
  beside the root (`files/gpu-native-metal` in the app's data dir). When present:
  1. installs `assets/gpu-native-metal[-mac]/NativeAdrenoMetal.bundle` into
     `root/System/Library/Extensions/NativeAdrenoMetal.bundle` (macOS uses the `-mac`
     asset with the `Contents/MacOS` layout, same destination directory as reims uses for
     macOS today);
  2. creates the empty `root/System/Library/Extensions/NativeAdrenoMetal.publish` marker
     (`nm_check_publish_marker()` in the bundle requires it or returns nil);
  3. returns `Launch(null, ["--gpu-kgsl", "/dev/kgsl-3d0"])`: no `gpu-host` is started, and
     ikernel enables the NativeAdreno client (`kernel/native_adreno.cpp`) and publishes
     `MetalPluginName=NativeAdrenoMetal`, `MetalPluginClassName=NativeAdrenoMetalDevice`
     in the `IOAcceleratorES` node instead of reims's.
* The reims bundle stays in `root/System/Library/Extensions` if it was there from earlier
  boots; Metal picks the bundle by `MetalPluginName`, so that is harmless. Removing the
  marker file turns the NativeMetal mode off without touching the APK.

## 3. macOS specifics

* iDroid's macOS guest (experimental, `Device.MAC`, macOS 27.2.1 MacBook Air M1) uses the
  same registry entry and the same `0x4147` user client; the ikernel client and KGSL path
  are shared with iOS.
* The macOS bundle is the `TARGET_OS_OSX` build of the same source: a
  `NativeAdrenoMetalDevice : IOGPUMetalDevice` discovery shell that registers through
  Metal's accelerator-service mechanism, links against the guest's private
  `IOGPU.framework`, and uses the `Contents/MacOS` layout — the same shape as iDroid's
  `bundle-mac/reims-graphics.bundle` (see `scripts/build-gpu.sh`'s macOS bundle target).
* Its bundle base class and the `GPUBundles` cache paths in the source
  (`nm_check_publish_marker` uses `…/NativeAdrenoMetal.bundle/Contents/MacOS` →
  `…/Extensions/NativeAdrenoMetal.publish`) still resolve to the same marker location
  iDroid's staging writes.
* Presentation for the macOS guest stays on iDroid's existing swap path
  (`kernel/iokit.cpp`, surface RAM + display link / panel fallback); NativeMetal's own DPU
  scanout / NGP handoff (`0x4148 'AH'`, `0x5343 'SC'`) is not used and ikernel answers
  those open types with `kIOReturnUnsupported`.

## 4. Remaining before a first boot

1. Build the bundles on a Mac (above) and put them in the APK; set `gpu-native-metal` and
   boot with an iDroid install that has firmware prepared.
2. `BO_IMPORT` (IOSurface / pool pages → BO) is in `kernel/native_adreno.cpp`: it ADDR
   imports the guest's own mapped pages at the page holding `address`, returns
   `iova = kgsl_gpuaddr + delta` from BO_MAP, and advertises `HOST_IMPORT`; CPU mapping of
   imported BOs is refused (the guest already maps them). Untested on a real boot — if the
   first boot faults on imported textures, check this path first.
3. First-boot diagnostics: `ikernel --gpu-kgsl` logs `native_adreno:` lines on KGSL open,
   a chip-id mismatch, `GPU_COMMAND` errno, and a failed `BO_IMPORT` (with its address).
