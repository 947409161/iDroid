// SPDX-License-Identifier: GPL-3.0-or-later

// NativeMetal's kernel client (UniXNU `NativeAdrenoABI.h` v2), answered by KGSL
// (`/dev/kgsl-3d0`) instead of UniXNU's Adreno740 kernel driver. NativeMetal's
// guest Metal bundle (`NativeAdrenoMetal.bundle`, class `NativeAdrenoMetalDevice`)
// opens the accelerator with connect type 0x4147 and speaks the ABI through
// tunneled struct methods (`[u32 'NTNL'][u32 method][payload]`), mapping BO CPU
// views with IOConnectMapMemory64(&token) — see gpu/native-metal/PHASE1-INTERFACE-MAP.md.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace idroid::native_adreno {

// --gpu-kgsl [NODE]: use the NativeAdreno client on KGSL. NODE defaults to /dev/kgsl-3d0.
bool use(const char* node);
// Whether there is a KGSL device for the accelerator registry entry.
bool present();

// IOServiceOpen / IOServiceClose on the accelerator for this client type.
int32_t open(uint32_t type);
void close(uint32_t type);
// The exec'd address space is gone: forget mappings and the process's KGSL state.
void reset();
// Around the guest's fork: hold the lock across it; a child drops the parent's state.
void before_fork();
void after_fork(bool child);

// A user-client struct method on this client: the tunneled NativeAdrenoABI call.
int32_t method(uint32_t selector, const std::string& struct_in, uint64_t struct_out_max,
               std::vector<uint8_t>& struct_out);

// io_connect_map_memory_into_task for this client's connections: `memory_type` is the
// token BO_CPU_MAP returned (the BO's pages) or 'STAT' (0x53544154, the status page).
int32_t map_memory(uint32_t memory_type, uint64_t* addr, uint64_t* size);
// io_connect_unmap_memory_from_task: the mapping of `memory_type` is gone.
void unmap_memory(uint32_t memory_type);

}  // namespace idroid::native_adreno
