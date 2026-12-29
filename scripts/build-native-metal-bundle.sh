#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds NativeMetal's guest Metal driver bundle (NativeAdrenoMetal.bundle) for iDroid's
# iOS and macOS guests, to be used with ikernel's NativeAdreno-over-KGSL client
# (`--gpu-kgsl`, kernel/native_adreno.cpp; gpu/native-metal/PHASE1-INTERFACE-MAP.md).
#
# Runs on a Mac with Xcode (the only host with an Apple SDK):
#   scripts/build-native-metal-bundle.sh [ios] [macos]
#   NM_SRC=/path/to/NativeMetal scripts/build-native-metal-bundle.sh ios macos
#
# Inputs:
#   NM_SRC          NativeMetal source tree (default: ../nativemetal, ../NativeMetal, ../nm)
#   NM_MESA_SRC     pinned Mesa 85fda3b36405 source tree   } optional: with a host build of
#   NM_MESA_BUILD   matching macOS build dir (libnir.a…)    } Mesa the AIR compiler is linked;
#                                                           } without it the bundle is built
#                                                           } with -DNM_V2_NO_AIR_COMPILER=1
#                                                           } (device/Metal objects work, but
#                                                           } shader compilation is a no-op)
#   CARGO           cargo executable (default: cargo)
#   OUT             output dir (default: build/gpu/native-metal)
#
# Outputs:
#   $OUT/bundle-ios/NativeAdrenoMetal.bundle/            flat iOS bundle (arm64e)
#   $OUT/bundle-ios/NativeAdrenoMetal.publish            publish marker beside it
#   $OUT/bundle-mac/NativeAdrenoMetal.bundle/Contents/…  macOS bundle (arm64e + arm64 universal)
#   $OUT/bundle-mac/NativeAdrenoMetal.publish
#
# The bundle is a Metal driver plugin: Metal loads it for the accelerator registry entry
# whose MetalPluginName/MetalPluginClassName ikernel publishes when the NativeAdreno client
# is present (kernel/iokit.cpp); app/src/.../Gpu.java stages it, and the marker, into
# root/System/Library/Extensions when a file `gpu-native-metal` sits beside the root.
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD

if [ "$(uname -s)" != Darwin ]; then
  echo "build-native-metal-bundle.sh: needs macOS with Xcode (xcrun), not $(uname -s)" >&2
  exit 1
fi

NM=${NM_SRC:-}
if [ -z "$NM" ]; then
  for c in ../nativemetal ../NativeMetal ../nm; do
    [ -f "$c/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm" ] && NM=$c && break
  done
fi
[ -n "$NM" ] && [ -f "$NM/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm" ] || {
  echo "build-native-metal-bundle.sh: set NM_SRC to a checkout of UniXNU/NativeMetal" >&2
  exit 1
}
NM=$(cd "$NM" && pwd)

OUT=${OUT:-$ROOT/build/gpu/native-metal}
CARGO=${CARGO:-cargo}
MESA_SRC=${NM_MESA_SRC:-}
MESA_BUILD=${NM_MESA_BUILD:-}
WITH_AIR=0
if [ -n "$MESA_SRC" ] && [ -n "$MESA_BUILD" ]; then
  [ -f "$MESA_BUILD/src/compiler/nir/libnir.a" ] || {
    echo "NM_MESA_BUILD has no src/compiler/nir/libnir.a: make a macOS build of the pinned Mesa" >&2
    exit 1
  }
  WITH_AIR=1
fi

VARIANTS=("$@")
[ ${#VARIANTS[@]} -gt 0 ] || VARIANTS=(ios macos)

PM4_SOURCES=(ib_writer.cpp emitter.cpp sysmem_3d.cpp gmem_a740.cpp ubwc_a740.cpp descriptors_a740.cpp)
AIR_SOURCES=(mtlb_parser.cpp bitcode_reader.cpp air_metadata.cpp air_to_nir.cpp ir3_pipeline.cpp air_to_nir_cabi.cpp air_cache.cpp)
MESA_LIBS=(src/freedreno/ir3/libfreedreno_ir3.a src/freedreno/isa/libir3encode.a
  src/freedreno/isa/libir3decode.a src/freedreno/common/libfreedreno_common.a
  src/compiler/nir/libnir.a src/compiler/isaspec/libisaspec.a src/compiler/libcompiler.a
  src/util/libmesa_util.a src/c11/impl/libmesa_util_c11.a src/util/libmesa_util_simd.a
  src/util/blake3/libblake3.a)

# NativeMetal's Rust staticlib: coarse-grained C ABI (metal-plan + backend-xnu-adreno + FFI).
# arm64e is what Metal drivers are on iOS/macOS arm64e processes; Rust ships both as tier-3
# targets (rustup target add arm64e-apple-ios / arm64e-apple-darwin).
RUST_TARGET_IOS=arm64e-apple-ios
RUST_TARGET_MAC_E=arm64e-apple-darwin
RUST_TARGET_MAC_64=aarch64-apple-darwin

have_rust_target() {
  rustc --print target-list 2>/dev/null | grep -qx "$1"
}

# rust_target_lib <target> -> prints the .a path
build_ffi() {
  local t=$1
  if ! have_rust_target "$t"; then
    echo "build-native-metal-bundle.sh: rustc has no target $t (need a rustc with arm64e targets)" >&2
    echo "  try: rustup target add $t   (or a nightly with -Z build-std)" >&2
    return 1
  fi
  local tdir="${CARGO_TARGET_DIR:-$OUT/cargo}"
  if ! "$CARGO" build --manifest-path "$NM/Cargo.toml" -p native-metal-v2-ffi --release --target "$t" \
      --target-dir "$tdir" >/dev/null 2>&1; then
    # arm64e are tier-3 targets: no prebuilt std. With a nightly toolchain + rust-src,
    # build std from source for it (rustup toolchain install nightly --component rust-src).
    echo "  retry $t with nightly -Z build-std" >&2
    "$CARGO" +nightly build --manifest-path "$NM/Cargo.toml" -p native-metal-v2-ffi --release \
      --target "$t" --target-dir "$tdir" -Z build-std=std,panic_abort >/dev/null
  fi
  echo "$tdir/$t/release/libnative_metal_v2_ffi.a"
}

# build_arch <variant ios|macos> <arch> <rust_target> <objdir> -> echoes link objects
build_arch() {
  local variant=$1 arch=$2 rtarget=$3 obj=$4
  mkdir -p "$obj"
  local sdkname sdk
  sdkname=$([ "$variant" = ios ] && echo iphoneos || echo macosx)
  sdk=$(xcrun --sdk "$sdkname" --show-sdk-path)
  # NativeMetal targets iOS/macOS 27; use the runner's SDK version when it is older, or
  # NM_MIN_OS to pin one (the guest runs 27.x).
  local sdkver
  sdkver=$(xcrun --sdk "$sdkname" --show-sdk-version 2>/dev/null || echo 27.0)
  local min=${NM_MIN_OS:-$sdkver}
  local triple minver
  if [ "$variant" = ios ]; then
    triple="$arch-apple-ios$min"; minver="-miphoneos-version-min=$min"
  else
    triple="$arch-apple-macos$min"; minver="-mmacosx-version-min=$min"
  fi

  local includes=(
    "-I$NM/schema/include"
    "-I$NM/cpp/pm4-a740/include"
    "-I$NM/cpp/pm4-a740/third_party/mesa-registers/generated"
    "-I$NM/objc/NativeAdrenoMetalV2"
  )
  local extra_air=()
  local air_objs=()
  if [ "$WITH_AIR" = 1 ]; then
    includes+=("-I$NM/cpp/air-to-nir/include" "-I$NM/cpp/air-to-nir/src")
    extra_air=(
      -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DNM_AIR_HAS_MESA=1 -DNDEBUG
      -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0
      -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1
      -isystem "$MESA_SRC/include" -isystem "$MESA_SRC/src" -isystem "$MESA_SRC/src/compiler"
      -isystem "$MESA_SRC/src/compiler/nir" -isystem "$MESA_SRC/src/freedreno"
      -isystem "$MESA_SRC/src/freedreno/common" -isystem "$MESA_SRC/src/freedreno/ir3"
      -isystem "$MESA_BUILD/src" -isystem "$MESA_BUILD/src/compiler"
      -isystem "$MESA_BUILD/src/compiler/nir" -isystem "$MESA_BUILD/src/freedreno/ir3"
      -isystem "$MESA_BUILD/src/freedreno/isa"
    )
  fi

  local ccflags=(-target "$triple" -isysroot "$sdk" -O2 -g -fstack-protector-strong -std=c++20
    -Wall -Wextra -Werror -Wno-missing-field-initializers
    "${includes[@]}" "${extra_air[@]}")
  [ "$WITH_AIR" = 1 ] || ccflags+=(-DNM_V2_NO_AIR_COMPILER=1)

  local objs=()
  for f in "${PM4_SOURCES[@]}"; do
    xcrun clang++ "${ccflags[@]}" -c "$NM/cpp/pm4-a740/src/$f" -o "$obj/pm4_${f%.cpp}.o"
    objs+=("$obj/pm4_${f%.cpp}.o")
  done
  if [ "$WITH_AIR" = 1 ]; then
    for f in "${AIR_SOURCES[@]}"; do
      xcrun clang++ "${ccflags[@]}" -c "$NM/cpp/air-to-nir/src/$f" -o "$obj/air_${f%.cpp}.o"
      air_objs+=("$obj/air_${f%.cpp}.o")
    done
  fi
  xcrun clang++ "${ccflags[@]}" -fobjc-arc -Wno-deprecated-declarations \
    -c "$NM/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm" -o "$obj/NativeAdrenoMetalV2.o"
  xcrun clang -target "$triple" -isysroot "$sdk" -O2 -g -fstack-protector-strong -Wall -Wextra -Werror \
    -c "$NM/objc/NativeAdrenoMetalV2/RustPacBoundary.c" -o "$obj/RustPacBoundary.o"
  objs+=("$obj/NativeAdrenoMetalV2.o" "$obj/RustPacBoundary.o" "${air_objs[@]}")

  local ffi
  ffi=$(build_ffi "$rtarget")
  local libs=("$ffi")
  if [ "$WITH_AIR" = 1 ]; then
    for l in "${MESA_LIBS[@]}"; do libs+=("$MESA_BUILD/$l"); done
    libs+=(-lz)
    for d in /opt/homebrew/lib /usr/local/lib; do
      if [ -e "$d/libzstd.dylib" ] || [ -e "$d/libzstd.a" ]; then libs+=("-L$d" -lzstd); break; fi
    done
  fi

  local frameworks=(-framework Metal -framework Foundation -framework IOKit -framework IOSurface -framework OSLog)
  if [ "$variant" = macos ]; then
    # NativeAdrenoMetalDevice subclasses IOGPUMetalDevice from the private IOGPU framework;
    # iDroid's macOS guest has it, and gpu/bundle/compat/IOGPU.framework is the link stub.
    frameworks+=(-F "$ROOT/gpu/bundle/compat" -framework IOGPU)
  fi
  echo "  link $variant/$arch"
  xcrun clang++ -target "$triple" -isysroot "$sdk" "$minver" -bundle -dead_strip \
    -Wl,-undefined,dynamic_lookup \
    "${objs[@]}" "${libs[@]}" "${frameworks[@]}" \
    -o "$obj/NativeAdrenoMetal"
}

write_plist_ios() {
  cat > "$1" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleExecutable</key><string>NativeAdrenoMetal</string>
  <key>CFBundleIdentifier</key><string>org.blu-sharky.NativeAdrenoMetalV2</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>NativeAdrenoMetal</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>DTPlatformName</key><string>iphoneos</string>
  <key>MinimumOSVersion</key><string>27.0</string>
  <key>NSPrincipalClass</key><string>NativeAdrenoMetalDevice</string>
</dict>
</plist>
EOF
}

write_plist_mac() {
  cat > "$1" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleExecutable</key><string>NativeAdrenoMetal</string>
  <key>CFBundleIdentifier</key><string>org.blu-sharky.NativeAdrenoMetalV2</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>NativeAdrenoMetal</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>DTPlatformName</key><string>macosx</string>
  <key>LSMinimumSystemVersion</key><string>27.0</string>
  <key>NSPrincipalClass</key><string>NativeAdrenoMetalDevice</string>
</dict>
</plist>
EOF
}

mkdir -p "$OUT"
for v in "${VARIANTS[@]}"; do
  case "$v" in
    ios)
      B="$OUT/bundle-ios/NativeAdrenoMetal.bundle"
      rm -rf "$B"; mkdir -p "$B" "$OUT/obj-ios"
      echo "== NativeAdrenoMetal.bundle (iOS, arm64e)"
      build_arch ios arm64e "$RUST_TARGET_IOS" "$OUT/obj-ios"
      cp "$OUT/obj-ios/NativeAdrenoMetal" "$B/NativeAdrenoMetal"
      write_plist_ios "$B/Info.plist"
      : > "$OUT/bundle-ios/NativeAdrenoMetal.publish"
      codesign --force --sign - "$B" 2>/dev/null || echo "  (codesign skipped)"
      echo "built $B"
      ;;
    macos)
      B="$OUT/bundle-mac/NativeAdrenoMetal.bundle"
      rm -rf "$B"; mkdir -p "$B/Contents/MacOS" "$OUT/obj-mac-arm64e" "$OUT/obj-mac-arm64"
      echo "== NativeAdrenoMetal.bundle (macOS, arm64e + arm64)"
      build_arch macos arm64e "$RUST_TARGET_MAC_E" "$OUT/obj-mac-arm64e"
      build_arch macos arm64  "$RUST_TARGET_MAC_64" "$OUT/obj-mac-arm64"
      lipo -create "$OUT/obj-mac-arm64e/NativeAdrenoMetal" "$OUT/obj-mac-arm64/NativeAdrenoMetal" \
        -output "$B/Contents/MacOS/NativeAdrenoMetal"
      write_plist_mac "$B/Contents/Info.plist"
      : > "$OUT/bundle-mac/NativeAdrenoMetal.publish"
      codesign --force --sign - "$B" 2>/dev/null || echo "  (codesign skipped)"
      echo "built $B"
      ;;
    *) echo "unknown variant $v (want ios or macos)" >&2; exit 2 ;;
  esac
done
echo "done: $OUT (pack with scripts/build-apk.sh; enable in the app with a 'gpu-native-metal' file beside the root)"
