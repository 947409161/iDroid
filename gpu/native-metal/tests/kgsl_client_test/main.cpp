// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone on-device test of ikernel's NativeAdreno client (kernel/native_adreno.cpp)
// against the real /dev/kgsl-3d0, with the ABI calls fed exactly as the tunnel delivers
// them ([u32 'NTNL'][u32 method][payload]) — no iOS guest, no ikernel, no GPU host.
// Build: gpu/native-metal/tests/kgsl_client_test/build.sh (aarch64 Linux, static).

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "native_adreno.h"

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++g_failures;
}

void put32(std::string& s, uint32_t v) {
  char b[4];
  memcpy(b, &v, 4);
  s.append(b, 4);
}
void put64(std::string& s, uint64_t v) {
  char b[8];
  memcpy(b, &v, 8);
  s.append(b, 8);
}
uint32_t rd32(const std::vector<uint8_t>& v, size_t off) {
  uint32_t x = 0;
  if (off + 4 <= v.size()) memcpy(&x, v.data() + off, 4);
  return x;
}
uint64_t rd64(const std::vector<uint8_t>& v, size_t off) {
  uint64_t x = 0;
  if (off + 8 <= v.size()) memcpy(&x, v.data() + off, 8);
  return x;
}

constexpr uint32_t kMagic = 0x4E544E4Cu;  // 'NTNL'

int32_t call(uint32_t method, const std::string& payload, std::vector<uint8_t>& out,
             uint64_t out_max = 4096) {
  std::string in;
  put32(in, kMagic);
  put32(in, method);
  in.append(payload);
  return idroid::native_adreno::method(0, in, out_max, out);
}

}  // namespace

int main() {
  using namespace idroid;
  check(native_adreno::use("/dev/kgsl-3d0"), "use(/dev/kgsl-3d0)");
  check(native_adreno::present(), "present()");

  std::vector<uint8_t> out;
  check(native_adreno::method(0, std::string("\x4c\x4e\x54\x4e\xff\xff\xff\xff", 8), 0, out) == 0,
        "selector probe (method 0xFFFFFFFF)");

  // QUERY
  {
    std::string p;
    put32(p, 2);  // abi_version
    put32(p, 48);
    put32(p, 40);
    put32(p, 0);
    put64(p, 0);
    const int32_t r = call(1, p, out);
    check(r == 0 && out.size() == 24 && rd32(out, 0) == 2, "QUERY");
    const uint32_t flags = rd32(out, 12);
    const uint32_t want = 1 | 2 | 4 | 8 | 64;  // HOST_IMPORT|OWNED_COHERENT|MEMORY_PRESSURE|SUBMIT_MANIFEST|FLEX
    check((flags & want) == want, "QUERY flags (HOST_IMPORT|OWNED_COHERENT|MANIFEST|FLEX)");
    printf("     max_bo=0x%llx flags=0x%x\n", (unsigned long long)rd64(out, 16), flags);
  }

  // GET_DEVICE_INFO
  {
    const int32_t r = call(15, "", out);
    check(r == 0 && out.size() == 64 && rd32(out, 0) == 0x43050a01u, "GET_DEVICE_INFO (chip 0x43050a01)");
    printf("     gmem=%u gmem_base=0x%llx hbb=%u swizzle=%u ubwc_ver=%u\n", rd32(out, 4),
           (unsigned long long)rd64(out, 8), rd32(out, 40), rd32(out, 44), rd32(out, 52));
  }

  // BO_ALLOC -> BO_MAP -> BO_CPU_MAP -> map_memory -> SUBMIT -> WAIT_FENCE -> GET_TIMESTAMP
  uint64_t handle = 0, iova = 0, fence = 0;
  uint32_t token = 0;
  uint64_t va = 0, va_len = 0;
  {
    std::string p;
    put64(p, 65536);
    put32(p, 12);
    put32(p, 0);
    const int32_t r = call(2, p, out);
    handle = rd64(out, 0);
    check(r == 0 && out.size() == 8 && handle != 0, "BO_ALLOC 64 KiB");
    printf("     handle=%llu\n", (unsigned long long)handle);
  }
  {
    std::string p;
    put64(p, handle);
    put64(p, 0);   // iova: let the kernel place it
    put32(p, 3);   // RW
    put32(p, 1);   // writeback
    put32(p, 3);   // inner shareable
    put32(p, 0);
    const int32_t r = call(3, p, out);
    iova = rd64(out, 0);
    check(r == 0 && out.size() == 8 && iova != 0, "BO_MAP");
    printf("     iova=0x%llx\n", (unsigned long long)iova);
  }
  {
    std::string p;
    put64(p, handle);
    const int32_t r = call(13, p, out);
    token = rd32(out, 0);
    const uint64_t bytes = rd64(out, 8);
    check(r == 0 && out.size() == 16 && token != 0 && bytes == 65536, "BO_CPU_MAP");
    const int32_t m = native_adreno::map_memory(token, &va, &va_len);
    check(m == 0 && va != 0 && va_len == 65536 && (va & 4095) == 0, "map_memory(token)");
    printf("     token=%u va=0x%llx len=%llu\n", token, (unsigned long long)va,
           (unsigned long long)va_len);
  }
  if (va) {
    // Four type-0 NOP dwords as the IB (CP NOP: bits 31:28 == 0).
    memset(reinterpret_cast<void*>(va), 0, 16);
    std::string p;
    put32(p, 1);   // buffer_count
    put32(p, 0);
    put64(p, 0);   // queue: default
    put64(p, 0);   // wait_fence
    put64(p, 0);   // wait_timeout_ns
    put64(p, handle);
    put64(p, iova);
    put64(p, 16);  // IB bytes
    const int32_t r = call(5, p, out);
    fence = rd64(out, 0);
    check(r == 0 && out.size() == 8 && fence != 0, "SUBMIT (NOP IB)");
    printf("     fence=0x%llx\n", (unsigned long long)fence);
    if (fence) {
      std::string w;
      put64(w, fence);
      put64(w, 2000000000ull);  // 2 s
      const int32_t wr = call(6, w, out);
      check(wr == 0, "WAIT_FENCE");
      printf("     wait rc=0x%x\n", wr);
    }
  }
  {
    const int32_t r = call(7, "", out);
    check(r == 0 && out.size() == 8, "GET_TIMESTAMP");
    printf("     ticks=0x%llx\n", (unsigned long long)rd64(out, 0));
  }

  // BO_IMPORT: a mapped memfd range as a BO, both page-aligned and offset into a page.
  {
    const size_t sz = 65536;
    const int mfd = static_cast<int>(syscall(SYS_memfd_create, "kgsl-import-test", 2));
    void* base = nullptr;
    if (mfd >= 0 && ftruncate(mfd, sz) == 0) {
      base = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
      if (base != MAP_FAILED) memset(base, 0x5a, sz);
    }
    if (mfd < 0 || base == nullptr || base == MAP_FAILED) {
      check(false, "BO_IMPORT (test memfd mapping)");
    } else {
      for (int pass = 0; pass < 2; ++pass) {
        const uint64_t at = reinterpret_cast<uint64_t>(base) + (pass ? 512u : 0u);
        const uint64_t bytes = 4096;
        std::string p;
        put64(p, at);
        put64(p, bytes);
        const int32_t r = call(16, p, out);
        const uint64_t h = rd64(out, 0);
        const bool ok = r == 0 && out.size() == 8 && h != 0;
        check(ok, pass ? "BO_IMPORT (address + 512)" : "BO_IMPORT (page aligned)");
        if (ok) {
          std::string mp;
          put64(mp, h);
          put64(mp, 0);
          put32(mp, 3);
          put32(mp, 1);
          put32(mp, 3);
          put32(mp, 0);
          const int32_t mr = call(3, mp, out);
          const uint64_t mi = rd64(out, 0);
          check(mr == 0 && out.size() == 8 && mi != 0, "BO_MAP (imported)");
          printf("     imported handle=%llu iova=0x%llx\n", (unsigned long long)h,
                 (unsigned long long)mi);
          if (pass == 1) check((mi & 4095) == 512, "BO_MAP iova carries the 512-byte page delta");
          std::string fp;
          put64(fp, h);
          check(call(4, fp, out) == 0, "BO_FREE (imported)");
        }
      }
      munmap(base, sz);
    }
    if (mfd >= 0) close(mfd);
  }

  if (token) native_adreno::unmap_memory(token);
  if (handle) {
    std::string p;
    put64(p, handle);
    check(call(4, p, out) == 0, "BO_FREE");
  }
  native_adreno::close(0x4147);
  native_adreno::reset();
  printf("%s (%d failures)\n", g_failures ? "FAILED" : "ALL PASSED", g_failures);
  return g_failures ? 1 : 0;
}
