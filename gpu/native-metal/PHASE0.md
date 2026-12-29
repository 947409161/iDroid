# NativeMetal -> iDroid: Phase 0 (KGSL backend)

Status 2026-12-29: **done on MEIZU 21 Note (SM8550 / Adreno 740, kernel 5.15.119, Android 17)**.

The Phase-0 patch (`phase0-backend-kgsl.patch`) applies to `UniXNU/NativeMetal`
(clone at /workspace/nativemetal, branch `phase0-kgsl-backend`, commit c1879f3)
and adds an Android KGSL backend so NativeMetal's PM4 stack runs through
`/dev/kgsl-3d0` instead of `drm/msm`:

* `rust/backend-kgsl/` - Contract-1 primitives over KGSL ioctls
  (`GPUOBJ_ALLOC/INFO/FREE/SYNC`, `DRAWCTXT_CREATE`, `GPU_COMMAND` with
  `KGSL_CMDLIST_IB` + timestamp syncpoints, `DEVICE_WAITTIMESTAMP_CTXTID`,
  `CMDSTREAM_READTIMESTAMP_CTXTID`), plus `probe_kgsl_json` (same layout as
  `probe_drm_msm_json`).
* `rust/runner-tablet/` - `RealGpu` enum (`Msm | Kgsl`); the backend is chosen
  by node path, `--probe-only /dev/kgsl-3d0` works too.

Build/run:
```sh
cd /workspace/nativemetal
cargo build --release --target aarch64-unknown-linux-musl -p runner-tablet
# push to device, then as root/su:
pm4-runner --probe-only /dev/kgsl-3d0
pm4-runner --serve 127.0.0.1:7400 --drm-node /dev/kgsl-3d0
# client (same phone's Linux chroot works, loopback is shared):
nm-harness --rpc-hello 127.0.0.1:7400
nm-harness --rpc-smoke-3d 127.0.0.1:7400
nm-harness --rpc-smoke-frame2 127.0.0.1:7400
nm-harness --rpc-bisect-gmem 127.0.0.1:7400
nm-harness --rpc-bisect-sysmem 127.0.0.1:7400
nm-harness --rpc-recovery 127.0.0.1:7400
```

Results: probe OK (chip 0x43050a01, Adreno740v2, gmem 3 MiB, ubwc_mode 4);
smoke-3d 4/4 bit-exact (sysmem + GMEM + multi-tile GMEM 1024x1024, repeated 5x);
smoke-frame2 14/14; bisect-gmem 3/3; bisect-sysmem 3/3; recovery pass (fault
isolation + context reset as_gen 1 -> 2).

Gaps to close before Phase 1 (guest Metal -> gpu-host): see
`/workspace/nativemetal/rust/backend-kgsl/README.md` (cache-maintenance one-off
flakiness seen once, `query_faults` stub, gmem_base=0 from KGSL, no dma-buf
import / timeline fences yet).
