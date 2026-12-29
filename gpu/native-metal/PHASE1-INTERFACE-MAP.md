# NativeMetal → iDroid Phase 1: guest driver ↔ ikernel interface map

2026-12-29. Sources read: `UniXNU/NativeMetal` (`objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm`,
`rust/backend-xnu-adreno/src/{abi,transport}.rs`, `rust/native-metal-v2-ffi`) and
`947409161/iDroid` (`kernel/gpu.{h,cpp}`, `kernel/iokit.cpp`, `gpu/{host,bundle,patches}`,
`docs/contracts/gpu.md`).

## 0. Summary

NativeMetal is a **complete Metal driver bundle for iOS/macOS**: Objective-C++ subclasses
`_MTLDevice` (iOS) / `IOGPUMetalDevice` (macOS) and links, as one static library, the whole
compiler + command planner (`air-to-nir` → `metal-plan` → `pm4-a740`) and its own kernel
client (`backend-xnu-adreno`). It does **not** need metal2vulkan, Vulkan, Turnip, or a host
process doing the kext's work.

The iDroid side is therefore a swap of the guest driver plus a new IOKit user client in
ikernel:

```
 iOS process (Metal.framework)
   NativeAdrenoMetal.bundle (NativeAdrenoMetalDevice : _MTLDevice)   ← replaces reims-graphics.bundle
     └ Rust FFI → metal-plan/pm4 → backend-xnu-adreno transport
         IOServiceOpen(service, 0x4147 'AG') + IOConnectCallStructMethod(selector, [NTNL,method,payload])
                                  │
 ikernel (kernel/gpu.cpp → new native-adreno client)  ──►  KGSL (/dev/kgsl-3d0)  （Phase-0 backend已验证）
   IOKit: IOConnectMapMemory64(memory_type) → guest-visible BO pages / status page
```

What stays unchanged from today's reims pipeline:

* IOKit emulation, registry generation, Seccomp trap routing, `IOSurface` / surface RAM.
* The **presentation path**: swaps are driven by `kernel/iokit.cpp` + `kernel/display_link.h`
  (host `kPresent`/`kSwap`/`kShown`, or the panel-link fallback) on IOSurface pages. It does
  not know which Metal driver produced the pixels.
* The GPU link (`kernel/gpu_link.h`) is only needed if some work goes to `gpu-host`; see §5
  for the "ikernel does KGSL directly" recommendation.

What is *not* reusable: reims's `RgfxAccelerator` node properties, its `'RGFX'` client
methods (`kernel/gpu.cpp` `kBundleClient`), `gpu-host`'s reims-vgpu/metal2vulkan device, and
the `--gpu-record` device record (a reims concept).

## 1. How Metal finds and loads the bundle (iDroid today)

`kernel/iokit.cpp` publishes the accelerator when `gpu::present()`:

```cpp
// iokit.cpp:982-1000
n.chain = {"RgfxAccelerator", "IOGPU", "IOAcceleratorES", "IOGraphicsAccelerator2",
           "IOAccelerator", "IOService", "IORegistryEntry", "OSObject"};
n.props = { IOClass=RgfxAccelerator, IOProviderClass=IOResources,
            IOMatchCategory=IOAcceleratorES,
            MetalPluginName="reims-graphics",
            MetalPluginClassName="RgfxMetalDevice", ... };
```

Metal loads `/System/Library/Extensions/<MetalPluginName>.bundle` and instantiates
`MetalPluginClassName` with `-initWithAcceleratorPort:(io_service_t)` (the bundle code:
`NativeAdrenoMetalDevice -initWithAcceleratorPort:` at mm:53857; on iOS it subclasses
`_MTLDevice`, returns a dynamically subclassed `NMV2MetalDevice`).

To load NativeMetal instead:

| Item | Value / action |
| --- | --- |
| `MetalPluginName` | `NativeAdrenoMetal` (bundle dir `NativeAdrenoMetal.bundle`) |
| `MetalPluginClassName` | `NativeAdrenoMetalDevice` |
| Bundle layout (iOS flat) | `/System/Library/Extensions/NativeAdrenoMetal.bundle/{Info.plist, NativeAdrenoMetal}` (arm64e, ad-hoc signed, same as reims's flat bundle) |
| Publish marker | `nm_check_publish_marker()` (mm:1875) requires `/System/Library/Extensions/NativeAdrenoMetal.publish` next to the bundle — create the empty file, otherwise `-initWithAcceleratorPort:` returns nil |
| Bundled resources | `Contents/Resources/air-cache` / `air-cache.nmpack` seed packs and the AIR/PSO cache dirs: bundle looks under its own `NSBundle` and `…/NativeAdrenoMetal.cache` paths; optional for bring-up (cache is rebuilt) |
| iOS compile paths | `#if TARGET_OS_OSX` → `IOGPUMetalDevice` + `IOGPU.framework`; else (`TARGET_OS_IPHONE`) → `_MTLDevice`, links Metal/Foundation/IOKit/IOSurface (same framework set as the reims bundle already built by `scripts/build-gpu.sh`) |

Keep `IOAcceleratorES` as `IOMatchCategory` and the `IOGPU`/`IOGraphicsAccelerator2`/
`IOAccelerator` class chain: Metal matches by those, not by the node name.

## 2. Driver → kernel transport (what ikernel must answer)

From `rust/backend-xnu-adreno/src/transport.rs` + `abi.rs`:

1. `IOServiceOpen(accelerator_service, mach_task_self(), 0x4147 /* 'AG' */, &connect)`.
   ikernel's `gpu::open(type)` currently accepts `kRgfxClient = 0x52474646`… (`'RGFX'`).
   It must also accept **`0x4147`** and tag that connection as the NativeAdreno client
   (separate method namespace from RGFX).
2. **Selector discovery**: the driver calls `IOConnectCallStructMethod(sel, {u32 'NTNL'
   = 0x4E544E4C, u32 0xFFFFFFFF}, out=NULL)` for `sel = 0..255` until the first
   `KERN_SUCCESS`; that selector is then used for every call. ikernel can simply answer
   the probe (`abi_method == 0xFFFF_FFFF`) with success on any selector, so selector `0`
   wins. (Fallback path: if all probes fail the driver maps memory type `0xC0DE` and polls
   a mailbox page with magic `'MAIL'`; not needed once the tunnel works.)
3. **Every call** is one struct method: input `[u32 magic=NTNL][u32 abi_method][payload]`,
   output = reply struct (sizes in §3). No scalar arguments.
4. **Memory mapping**: `IOConnectMapMemory64(connect, memory_type, task, &addr, &size, …)`
   - `memory_type = token` returned by `BO_CPU_MAP` (method 13) → the BO's CPU pages
     (mapped read-write into the calling process, length `NativeAdrenoAbiBoCpuMapReply.bytes`).
   - `memory_type = 0x53544154` (`'STAT'`) → the read-only 64-byte shared status page
     (`NativeAdrenoSharedStatus`, magic `'ADRS'` 0x4144_5253, version 1, seqlock), only if
     `QUERY` advertises `params_flags::STATUS_PAGE` (32). Can be left out initially.
   - `IOConnectUnmapMemory64(connect, token_or_STAT, task, addr)`.
5. Other open types in the ABI header — `0x4148 'AH'` (handoff) and `0x5343 'SC'` (scanout) —
   belong to UniXNU's cross-process handoff/DPU direct scanout and are not used by the
   Metal bundle's device path. Return `kIOReturnUnsupported` if asked.

## 3. The 21 ABI methods (`abi.rs` `mod method`)

Sizes are 64-bit (`aarch64`) `#[repr(C)]`. `NTNL` + method framing is added by the
transport, the sizes below are the payload structs.

| # | Method | Request → Reply (bytes) | Meaning | Phase-1 handling in ikernel |
| --- | --- | --- | --- | --- |
| 1 | `QUERY` | `NativeAdrenoAbiParams` 24 → 24 | `abi_version`, `input_bits`, `output_bits`, `flags`, `max_bo_bytes` | Answer `abi_version=2`, `input_bits=48`, `output_bits=40`, `max_bo_bytes` (e.g. 2 GiB), `flags` = only what you really implement: `SUBMIT_MANIFEST_FLEX(64)`, `MEMORY_PRESSURE(4)`, `OWNED_COHERENT(2)`; do **not** set `STATUS_PAGE`, `DPU_UBWC_MODE`, `UBWC_COMPANION_STATE` until implemented |
| 2 | `BO_ALLOC` | `BoAlloc{bytes,align_log2,contiguous}` 16 → `BoAllocReply{handle}` 8 | allocate guest BO | allocate backing pages shared with guest + a GPU VA (see §4) |
| 3 | `BO_MAP` | `BoMap{handle,iova,permissions,writeback,shareability,reserved}` 32 → `BoMapReply{iova}` 8 | map BO into GPU address space / return its GPU VA | KGSL assigns GPU VA at import time → return that `gpuaddr`, validate `permissions` (READ/WRITE, SHARE_INNER/OUTER) and reject flags we did not advertise; `iova != 0` fixed-address requests can be refused (`kIOReturnBadArgument`) until implemented |
| 4 | `BO_FREE` | `BoFree{handle}` 8 → – | free BO | free kgsl gpuobj + unmap guest pages |
| 5 | `SUBMIT` | `Submit{buffer_count,reserved,queue,wait_fence,wait_timeout_ns,buffers[128]{handle,iova,bytes}}` 3104 → `SubmitReply{fence}` 8 | submit IB list (QAIC: each `buffers[i]` is one IB at `iova` for `bytes`) | KGSL `GPU_COMMAND` with `KGSL_CMDLIST_IB` entries (Phase-0 `submit_ibs`), fence = KGSL context timestamp; `wait_fence` → timestamp syncpoint |
| 6 | `WAIT_FENCE` | `WaitFence{fence,timeout_ns}` 16 → – | block until fence | `DEVICE_WAITTIMESTAMP_CTXTID`（ms timeout；超时映射 `kIOReturnTimeout`） |
| 7 | `GET_TIMESTAMP` | – → `Timestamp{ticks}` 8 | GPU clock / retired timestamp | `CMDSTREAM_READTIMESTAMP_CTXTID` (RETIRED) or kgsl sysfs clock |
| 8 | `GET_STATUS` | – → `Status{faults,suspends}` 16 | fault/suspend counters | per-context / sysfs counters; 0 until implemented |
| 9 | `SET_METADATA` | `Metadata{handle,bytes,reserved,text[64]}` 80 → – | tag 64-byte metadata on anchor BO (`UBWP/UBWR/UBWI/UBWQ` companion tags, `DPU_UBWC_MODE`) | store per-BO; companion pairing methods are only needed for direct scanout (not in iDroid) |
| 10 | `GET_METADATA` | `Metadata` 80 → 80 | read back tag | store/echo |
| 11 | `CREATE_QUEUE` | `Queue{queue}` 8 → `QueueReply{queue}` 8 | create queue | one (or more) KGSL draw context(s); `queue` id returned |
| 12 | `CLOSE_QUEUE` | `Queue` 8 → – | destroy queue | destroy context |
| 13 | `BO_CPU_MAP` | `BoCpuMap{handle}` 8 → `BoCpuMapReply{token,reserved,bytes}` 16 | get mmap token | remember token → BO; guest then does `IOConnectMapMemory64(token)` |
| 14 | `BO_CPU_UNMAP` | `BoCpuUnmap{handle,token,reserved}` 16 → – | drop mapping | drop ikernel mapping |
| 15 | `GET_DEVICE_INFO` | – → `DeviceInfo` 64 | `chip_id`, `gmem_bytes`, `gmem_base`, `uche_trap_base`, `va_start`, `va_size`, `highest_bank_bit`, `ubwc_swizzle`, `macrotile_mode`, `ubwc_version`, `flags` | from Phase-0 KGSL probe: chip 0x43050a01, gmem 3 MiB, `ubwc_mode=4`, `highest_bank_bit=16`, `ubwc_swizzle=6`, `macrotile_mode=1`, `va_start` = KGSL VA base or schema constant |
| 16 | `BO_IMPORT` | `BoImport{address,bytes}` 16 → `BoAllocReply{handle}`? (same 8-byte reply as alloc) | import guest virtual memory (IOSurface pages) as a BO | translate guest VA → IOSurface/surface-RAM mapping already shared with host → import as GPU BO (§4). Needed for CAIOSurfaces (drawables) |
| 17 | `SET_PRIORITY` | `Priority{foreground,background}` 8 → – | foreground/background priority hints | context priority or no-op |
| 18 | `NOTE` | `Note{kind,count,words[30]}` 128 → – | telemetry note words | log/ignore |
| 19 | `SUBMIT_MANIFEST` | `SubmitManifest{base Submit 3104, manifest_flags u32, access_count u32, manifest_seq u64, accesses[40]{handle,offset_pages,pages_and_flags,cpu_tag}}` 4080 → `SubmitReply` 8 | submit with the list of touched buffers/pages for scoped cache maintenance | treat as `SUBMIT`; apply CPU cache clean/invalidate per access list or ignore (KGSL IOCOHERENT/WC handles it) |
| 20 | `GET_SURFACE_GEN` | `SurfaceGenQuery{handle}` 8 → `SurfaceGenReply{surface_gen}` 8 | scanout-protection surface generation | return 0 / `kIOReturnUnsupported` (only the DPU scanout path uses it) |
| 21 | `SUBMIT_MANIFEST_FLEX` | `SubmitManifestFlexHdr{48} + buffer_count×24 SubmitBuffer + access_count×24 Access` (≤ 4080) → `SubmitReply` 8 | same as 19, packed | same as 19 |

Notes on the wire details that matter (`abi.rs`):
* `manifest_flags`: `HAS_MANIFEST=1`, `COMPLETE=2`, `HAS_CPU_TAGS=4`, reason in bits 8-15.
* `access_flags`: `PAGE_COUNT_MASK=0x3FFF_FFFF`, `READ=1<<30`, `WRITE=1<<31`;
  `cpu_tag` (HAS_CPU_TAGS) bit63=1 | `(cpu_gen & 0x7fff_ffff) << 32` | iosurface seed.
* `params_flags`: `HOST_IMPORT=1`, `OWNED_COHERENT=2`, `MEMORY_PRESSURE=4`,
  `SUBMIT_MANIFEST=8`, `SUBMIT_MANIFEST_SEED=16`, `STATUS_PAGE=32`, `SUBMIT_MANIFEST_FLEX=64`,
  `IMPORT_RW_COHERENT=128`, `IMPORT_UNCACHED_PROBE=256`, `SCANOUT_CANCEL_RETURN=512`,
  `DPU_UBWC_MODE` bits 10-11, `UBWC_COMPANION_STATE=4096`.
* `map_perm`: `READ=1`, `WRITE=2`, `SHARE_OUTER=2`, `SHARE_INNER=3`;
  `map_flag::REQUIRE_UNCACHED=1`.
* Return values: 0 (`kIOReturnSuccess`) or IOKit error codes (`0xe00002c2` bad argument,
  `0xe00002c7` unsupported, `0xe00002bc` not ready…). The Rust side surfaces them as
  `XnuAdrenoError::IoKitError{method,status}`.

## 4. Memory model: how a guest BO becomes KGSL memory

Probed on the device 2026-12-29 (`/workspace/kgsl_ref/import_probe.c`, static aarch64,
run as su on MEIZU 21 Note):

* `kgsl_ioctl_gpuobj_import` on this kernel accepts **only** `KGSL_USER_MEM_TYPE_ADDR(2)`
  and `KGSL_USER_MEM_TYPE_DMABUF(3)` (`kgsl.c`: anything else → `-ENOTSUPP`). `ASHMEM(1)`
  is **not** accepted. KGSL cannot export a GPUOBJ (`GPUOBJ_EXPORT` does not exist).
* **ADDR import works**: `memfd_create` → `ftruncate` → `mmap(RW, MAP_SHARED)` → import with
  `{priv=&{virtaddr}, priv_len=size, type=ADDR}` → `rc=0`, `gpuaddr=0x4000000000`,
  `size=262144`, `flags=0x100060`; importing a 64 KiB sub-range at +0x10000 of the same
  mapping also succeeds. Requirements: `virtaddr` page-aligned, size a multiple of pages.
* **DMABUF import works**: `/dev/dma_heap/system` → `DMA_HEAP_IOCTL_ALLOC` (256 KiB) →
  `GPUOBJ_IMPORT type=DMABUF priv={fd}` → `rc=0`, `gpuaddr=0x4000000000`,
  `flags=0x8c100080` (IO-coherent write-back: bit 31 set, cache mode 3).
  Caveat: the heap node is `root:root 0444` on this phone; an unrooted app cannot open it
  `O_RDWR` (and `untrusted_app` SELinux access to `dma_heap` is unverified), so don't
  depend on it.

**Chosen shape — a shared "BO RAM" file, imported by address (no dma-buf, no root):**

1. The host side (or ikernel; whoever owns the fd) creates a `memfd` "BO RAM", reserves
   each BO as a page-aligned range in it, `mmap`s it RW, and imports the range into KGSL
   with `GPUOBJ_IMPORT type=ADDR` → `GPUOBJ_INFO` gives `gpuaddr` (the iOVA `BO_MAP`
   returns). The fd is handed to ikernel over the existing GPU-link `SCM_RIGHTS` path (the
   `PoolTake` pattern) or created by ikernel itself; either way every guest process maps
   the same pages through `IOConnectMapMemory64(token)`.
2. `BO_IMPORT(address, bytes)` for IOSurface-backed guest memory: iDroid already shares
   every IOSurface's pages with the host as the surface RAM file (`kernel/gpu.h
   surface_ram()`). The host `mmap`s that file and imports the surface's range by address
   the same way; guest VA → IOSurface lookup already exists (`kernel/iosurface.cpp`).
3. COHERENCY: ADDR imports get the cache attributes from the import `flags`
   (`cache mode bits 26-27`, `IOCOHERENT bit 31`). Phase-0 BOs came out write-combine
   (`0xC0000`); the DMABUF probe shows IO-coherent write-back is available on this kernel.
   Recommended: import ADDR ranges with `IOCOHERENT | WRITEBACK` (like the dma-buf probe's
   `0x8c100080`) where the driver asks for `OwnedCoherent`, else write-combine, and keep
   `IOCTL_KGSL_GPUOBJ_SYNC` clean/inv in the submit path as Phase 0 does. Leave
   `OWNED_COHERENT` out of `QUERY` until the guest-visible cache protocol (manifest
   accesses) is wired.

## 5. Where the KGSL work should run

Option 1 — **in ikernel** (recommended for Phase 1 bring-up): ikernel is a static C++20
binary in the app's sandbox and can open `/dev/kgsl-3d0` itself. The 21 methods are thin:
BO alloc/import (kgsl ioctls), SUBMIT → `IOCTL_KGSL_GPU_COMMAND`, WAIT/GET_TIMESTAMP →
timestamp ioctls, map memory → vm map of the shared file. No new gpu-link protocol and no
`gpu-host` dependency for the GPU path. The Phase-0 Rust `backend-kgsl` is the reference
implementation of every ioctl sequence (constants, struct sizes, flags).

Option 2 — **gpu-host** via a new gpu-link op set: keeps ikernel small, but `gpu-host`
today is the reims-vgpu/metal2vulkan device (`libreims_vgpu.so`, Vulkan device, control
ring); a NativeMetal path would be a second, parallel host mode that only does
alloc/import/submit/wait and the display link. Only worth it if display-presentation must
stay on the host path; otherwise reuse the existing panel-link fallback (§0).

Presentation with NativeMetal:
* CoreAnimation's swap flow lives in `iokit.cpp` (swaps on IOSurface ids, `gpu::swap_surface`
  / `gpu::present_surface`) and does not depend on the Metal bundle. With Option 1 the host
  presenter is absent, so ikernel uses its documented fallback "the guest shows the
  surface's pages itself, as copied frames on the panel link" (G5 in
  `docs/contracts/gpu.md`).
* `GET_SURFACE_GEN`, UBWC companion metadata, `SET_METADATA` tags and NGP `'SC'`/scanout
  open types exist for UniXNU's DPU direct scanout; none are required for the panel-link
  path.

## 6. Concrete change list in `idroid-fork`

| File | Change |
| --- | --- |
| `kernel/iokit.cpp` (~982-1000) | accelerator node properties selectable: `MetalPluginName/ClassName` = `NativeAdrenoMetal`/`NativeAdrenoMetalDevice` (e.g. switch on a boot flag/file such as `gpu-driver` beside the guest root, keeping reims as default until verified) |
| `kernel/gpu.h` | `kNativeAdrenoClient = 0x4147`, `kNativeStatusPageMemType = 0x53544154`, declarations for the new client + BO table + method dispatcher |
| `kernel/gpu.cpp` | `open(0x4147)`/`close`; `method(type==0x4147, selector, …)` parsing `[NTNL,method,payload]`; implement the §3 table; KGSL ioctls (port of Phase-0 `backend-kgsl`); BO table (handle → shared fd offset, gpuaddr, size, token, metadata); map-memory hook for `token`/`'STAT'` memory types |
| `kernel/iokit.cpp` (map/unmap memory trap 2863/2864 or the IOConnectMapMemory path used by user clients) | route user client `memory_type` to the native-adreno BO table when the connection is `0x4147` |
| `scripts/boot-gpu.sh`, app assets (`Gpu.java`/`build-apk.sh`) | stage `NativeAdrenoMetal.bundle` + empty `NativeAdrenoMetal.publish` into `/System/Library/Extensions` when running the NativeMetal mode |
| guest bundle build | new script building `NativeAdrenoMetalV2.mm` (+ `RustPacBoundary.c`, `air-to-nir`, `pm4-a740`, `native-metal-v2-ffi` staticlib) for `TARGET_OS_IPHONE`, arm64e, `-bundle -framework Metal -framework Foundation -framework IOKit -framework IOSurface`, flat `Info.plist` with `NSPrincipalClass=NativeAdrenoMetalDevice`, ad-hoc codesign |

## 7. Bring-up order / checkpoints

1. Build the iOS bundle for arm64e and load it in the iOS guest **without** GPU work:
   registry props swapped, bundle + marker in place (`/System/Library/Extensions`).
   Checkpoint: Metal reports the device (device name, `chip_id`/limits from `GET_DEVICE_INFO`),
   no `nil` device from `initWithAcceleratorPort:`.
2. Implement `QUERY`, `GET_DEVICE_INFO`, `CREATE_QUEUE` → Metal starts, creates command queues.
3. ~~§4 memory probe~~ **done** (see §4: ADDR import of a memfd mmap works, dma-buf heap
   also works but is root-only on this phone; ASHMEM is rejected). Remaining: open
   `/dev/kgsl-3d0` from the app's own uid/SELinux domain to confirm unrooted access; then
   `BO_ALLOC`/`BO_MAP`/`BO_CPU_MAP`/`IOConnectMapMemory64`/`BO_FREE`.
4. `SUBMIT` + `WAIT_FENCE` + `GET_TIMESTAMP` → first clear/present (CoreAnimation's first
   composite) with `GET_STATUS`/`NOTE` stubs.
5. `BO_IMPORT` for IOSurface-backed drawables; `SUBMIT_MANIFEST_FLEX` accepted (or
   advertise only `SUBMIT_MANIFEST`/neither, depending on what the driver tolerates).
6. Only then: `STATUS_PAGE`, `OWNED_COHERENT`, `SET/GET_METADATA` companion tags, priority.

## 8. First cut in the tree (2026-12-29)

Implemented in this fork (syntax-checked with `clang++ --target=aarch64-linux-gnu -std=c++20
-fsyntax-only` over every `CMakeLists.txt` source; **not built or booted yet** — the build
host has no Android NDK/cmake/ninja and iDroid's app data on the phone has no firmware):

* `kernel/native_adreno.{h,cpp}` — new, self-contained NativeAdrenoABI v2 client over KGSL:
  - KGSL uapi (msm-5.15): `DEVICE_GETPROPERTY`, `DRAWCTXT_CREATE/DESTROY`,
    `GPUOBJ_IMPORT(ADDR) + GPUOBJ_INFO + GPUOBJ_FREE`, `GPU_COMMAND`,
    `DEVICE_WAITTIMESTAMP_CTXTID`, `CMDSTREAM_READTIMESTAMP_CTXTID` (with size asserts and
    the same ioctl numbers as Phase-0 `backend-kgsl`).
  - BO backing: one `memfd` "BO RAM" per process, each BO = page range `mmap`ed here and
    imported with `KGSL_USER_MEM_TYPE_ADDR`, `IOCOHERENT|WRITEBACK` flags; guest maps the
    same range through `map_memory(token)` (`vm::allocate` + `MAP_SHARED|MAP_FIXED`).
  - Methods: QUERY (v2, `OWNED_COHERENT|MEMORY_PRESSURE|SUBMIT_MANIFEST|SUBMIT_MANIFEST_FLEX`,
    2 GiB max BO), BO_ALLOC/BO_MAP/BO_FREE, SUBMIT (IB list → `KGSL_CMDLIST_IB`, fences =
    `ctx<<32 | timestamp`), WAIT_FENCE (timestamp wait, timeout mapped), GET_TIMESTAMP,
    GET_STATUS (zeroes), SET/GET_METADATA (64-byte per-BO tag), CREATE/CLOSE_QUEUE (one
    KGSL context per queue, default context lazily), BO_CPU_MAP/UNMAP (token),
    GET_DEVICE_INFO (A740 from KGSL props), SET_PRIORITY (no-op), NOTE (no-op),
    SUBMIT_MANIFEST / SUBMIT_MANIFEST_FLEX (parsed, submitted as SUBMIT),
    GET_SURFACE_GEN (0), BO_IMPORT (below). `STATUS_PAGE` is not advertised.
  - BO_IMPORT: the guest's own mapped pages (IOSurface / pool blocks) imported to KGSL by
    ADDR at `address & ~0xFFF`, with the leading-page delta folded into the iova BO_MAP
    returns (`map_iova = kgsl_gpuaddr + delta`); `HOST_IMPORT` is now advertised. CPU
    mapping (BO_CPU_MAP / IOConnectMapMemory64) is refused for imported BOs, as the guest
    already maps those pages.
* `kernel/gpu.{h,cpp}` — hooks: `open/close/method` route connect type `0x4147` to the new
  client, `present()` is true when either the reims device or the NativeAdreno client is
  present, `reset()`/`before_fork()`/`after_fork()` forward to it.
* `kernel/iokit.cpp` — accelerator node publishes `MetalPluginName=NativeAdrenoMetal`,
  `MetalPluginClassName=NativeAdrenoMetalDevice` when `native_adreno::present()`;
  trap 2863/2864 route connect type `0x4147` to `map_memory`/`unmap_memory`.
* `kernel/main.cpp` — `--gpu-kgsl [NODE]` (default `/dev/kgsl-3d0`) enables the client and
  makes the accelerator present (independent of `--gpu`/`--gpu-record`).
* `CMakeLists.txt` — adds `kernel/native_adreno.cpp`.

Bundle build and staging are now written too (see `PHASE1-BUNDLE-AND-APP.md`):
`scripts/build-native-metal-bundle.sh` builds the iOS and macOS `NativeAdrenoMetal.bundle`
on a Mac, `scripts/build-apk.sh` packs them, and `Gpu.java` stages the right one plus the
publish marker and boots ikernel with `--gpu-kgsl` when a `gpu-native-metal` file sits
beside the root.

**On-device test of the client itself (2026-12-29, MEIZU 21 Note, run as su):**
`gpu/native-metal/tests/kgsl_client_test/` compiles the unmodified
`kernel/native_adreno.cpp` against stub `log.h`/`vm.h` (the "guest" address space is
just the test process) into a static aarch64 binary, feeds the ABI calls in the exact
tunnel framing (`[u32 'NTNL'][u32 method][payload]`) and runs it against the phone's real
`/dev/kgsl-3d0`:

```
$ /data/local/tmp/kgsl_client_test
PASS use(/dev/kgsl-3d0)                 PASS present()
PASS selector probe (method 0xFFFFFFFF)
PASS QUERY                              max_bo=0x80000000 flags=0x4f
PASS GET_DEVICE_INFO (chip 0x43050a01)  gmem=3145728 gmem_base=0x1000000 hbb=16 swizzle=6 ubwc_ver=4
PASS BO_ALLOC 64 KiB / BO_MAP (iova=0x4000000000) / BO_CPU_MAP / map_memory(token)
PASS SUBMIT (NOP IB, fence=0x2e00000001) / WAIT_FENCE / GET_TIMESTAMP (ticks=1)
PASS BO_IMPORT (page aligned, iova=0x4000010000)
PASS BO_IMPORT (address+512, iova=0x4000010200 = delta folded in) / BO_MAP / BO_FREE
ALL PASSED (0 failures)
```

So the KGSL sequences, wire struct layouts, tunnel framing, fence encoding and BO_IMPORT
delta handling of the ikernel client are exercised on the real GPU driver (a 4-dword
CP NOP IB submitted and waited on through `GPU_COMMAND`). What remains unverified is the
ikernel integration itself (fork/`vm::allocate` guest mappings, actual IOSurface mappings,
the Metal bundle and a full iOS/macOS boot), which needs the bundle built on a Mac and an
iDroid install with firmware.

