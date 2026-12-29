// SPDX-License-Identifier: GPL-3.0-or-later

// The NativeAdrenoABI v2 client over KGSL (/dev/kgsl-3d0). Constants, struct
// layouts and ioctl sequences mirror `gpu/native-metal/` Phase-0 `backend-kgsl`
// (verified on SM8550 / Adreno 740, kernel 5.15) and msm-5.15
// `include/uapi/linux/msm_kgsl.h` (KGSL_IOC_TYPE 0x09, ioctl table in kgsl_ioctl.c).

#include "native_adreno.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <utility>

#include "log.h"
#include "vm.h"

namespace idroid::native_adreno {
namespace {

constexpr int32_t kIOReturnError = static_cast<int32_t>(0xE00002BC);
constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xE00002BD);
constexpr int32_t kIOReturnNotReady = static_cast<int32_t>(0xE00002D8);
constexpr int32_t kIOReturnTimeout = static_cast<int32_t>(0xE00002D6);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);

// ---- KGSL uapi (msm-5.15) ----------------------------------------------------------------------

constexpr uint32_t kKgslIocType = 0x09;
constexpr uint64_t kgsl_ioc(uint32_t dir, uint32_t nr, size_t sz) {
  return static_cast<uint64_t>((dir & 3u) << 30) | (static_cast<uint64_t>(sz & 0x3FFFu) << 16) |
         (static_cast<uint64_t>(kKgslIocType & 0xFFu) << 8) | (nr & 0xFFu);
}

constexpr uint32_t kPropDeviceInfo = 0x1;
constexpr uint32_t kPropHighestBankBit = 0x17;
constexpr uint32_t kPropUbwcMode = 0x1B;
constexpr uint32_t kPropGpuVa64Size = 0x2C;

constexpr uint32_t kCtxNoGmemAlloc = 0x00000002;
constexpr uint32_t kCtxPreamble = 0x00000010;
constexpr uint32_t kCtxTypeVk = 5;
constexpr uint32_t kCtxTypeShift = 20;

constexpr uint32_t kCmdlistIb = 0x1;
constexpr uint32_t kObjlistMemobj = 0x8;
constexpr uint32_t kSyncpointTimestamp = 0;

constexpr uint32_t kTimestampRetired = 0x2;
constexpr uint64_t kMemFlagsIocoherent = 1ull << 31;
constexpr uint64_t kCacheModeWriteback = 3ull;
constexpr uint32_t kCacheModeShift = 26;

constexpr uint32_t kMemTypeAddr = 2;

// NativeAdrenoABI v2 method numbers and parameter flags (abi.rs / NativeAdrenoABI.h).
constexpr uint32_t kAbiVersion = 2;
constexpr uint32_t kMaxBoBytes = 2ull << 30;  // 2 GiB per BO
constexpr uint32_t kMethodProbe = 0xFFFFFFFFu;
enum Method : uint32_t {
  kQuery = 1,
  kBoAlloc = 2,
  kBoMap = 3,
  kBoFree = 4,
  kSubmit = 5,
  kWaitFence = 6,
  kGetTimestamp = 7,
  kGetStatus = 8,
  kSetMetadata = 9,
  kGetMetadata = 10,
  kCreateQueue = 11,
  kCloseQueue = 12,
  kBoCpuMap = 13,
  kBoCpuUnmap = 14,
  kGetDeviceInfo = 15,
  kBoImport = 16,
  kSetPriority = 17,
  kNote = 18,
  kSubmitManifest = 19,
  kGetSurfaceGen = 20,
  kSubmitManifestFlex = 21,
};
constexpr uint32_t kParamsHostImport = 1;
constexpr uint32_t kParamsOwnedCoherent = 2;
constexpr uint32_t kParamsMemoryPressure = 4;
constexpr uint32_t kParamsSubmitManifest = 8;
constexpr uint32_t kParamsSubmitManifestFlex = 64;
constexpr uint32_t kStatusPageMemType = 0x53544154;  // 'STAT'
constexpr uint32_t kMaxSubmitBuffers = 128;
constexpr uint32_t kMaxFlexBuffers = 32;

// Adreno 740 (SM8550) constants for GET_DEVICE_INFO.
constexpr uint32_t kAdreno740ChipId = 0x43050A01;
constexpr uint32_t kAdreno740GmemBytes = 3 * 1024 * 1024;
constexpr uint64_t kAdreno740GmemBase = 0x01000000;
constexpr uint64_t kAdreno740UcheTrapBase = 0x0001FFFFFFFFF000ull;
constexpr uint64_t kAdreno740VaStart = 0x0000000100000000ull;
constexpr uint64_t kAdreno740VaSize = 0x0000FFFF00000000ull;
constexpr uint32_t kAdreno740HighestBankBit = 16;
constexpr uint32_t kAdreno740UbwcSwizzle = 6;
constexpr uint32_t kAdreno740MacrotileMode = 1;
constexpr uint32_t kAdreno740UbwcVersion = 4;

struct KgslDeviceGetproperty {
  uint32_t type;
  uint64_t value;
  uint64_t sizebytes;
};
struct KgslDrawctxtCreate {
  uint32_t flags;
  uint32_t drawctxt_id;
};
struct KgslDrawctxtDestroy {
  uint32_t drawctxt_id;
};
struct KgslDeviceWaittimestampCtxtid {
  uint32_t context_id;
  uint32_t timestamp;
  uint32_t timeout;
};
struct KgslCmdstreamReadtimestampCtxtid {
  uint32_t context_id;
  uint32_t type;
  uint32_t timestamp;
};
struct KgslDevinfo {
  uint32_t device_id;
  uint32_t chip_id;
  uint32_t mmu_enabled;
  uint64_t gmem_gpubaseaddr;
  uint32_t gpu_id;
  uint64_t gmem_sizebytes;
};
struct KgslGpuobjAlloc {
  uint64_t size;
  uint64_t flags;
  uint64_t va_len;
  uint64_t mmapsize;
  uint32_t id;
  uint32_t metadata_len;
  uint64_t metadata;
};
struct KgslGpuobjFree {
  uint64_t flags;
  uint64_t priv;
  uint32_t id;
  uint32_t type;
  uint32_t len;
};
struct KgslGpuobjInfo {
  uint64_t gpuaddr;
  uint64_t flags;
  uint64_t size;
  uint64_t va_len;
  uint64_t va_addr;
  uint32_t id;
};
struct KgslGpuobjImportUseraddr {
  uint64_t virtaddr;
};
struct KgslGpuobjImport {
  uint64_t priv;
  uint64_t priv_len;
  uint64_t flags;
  uint32_t type;
  uint32_t id;
};
struct KgslGpuobjSyncObj {
  uint64_t offset;
  uint64_t length;
  uint32_t id;
  uint32_t op;
};
struct KgslGpuobjSync {
  uint64_t objs;
  uint32_t obj_len;
  uint32_t count;
};
struct KgslCommandObject {
  uint64_t offset;
  uint64_t gpuaddr;
  uint64_t size;
  uint32_t flags;
  uint32_t id;
};
struct KgslCommandSyncpoint {
  uint64_t priv;
  uint64_t size;
  uint32_t type;
};
struct KgslCmdSyncpointTimestamp {
  uint32_t context_id;
  uint32_t timestamp;
};
struct KgslGpuCommand {
  uint64_t flags;
  uint64_t cmdlist;
  uint32_t cmdsize;
  uint32_t numcmds;
  uint64_t objlist;
  uint32_t objsize;
  uint32_t numobjs;
  uint64_t synclist;
  uint32_t syncsize;
  uint32_t numsyncs;
  uint32_t context_id;
  uint32_t timestamp;
};

constexpr uint64_t kIoctlGetproperty = kgsl_ioc(3, 0x2, sizeof(KgslDeviceGetproperty));
constexpr uint64_t kIoctlWaitTimestampCtxtid = kgsl_ioc(1, 0x7, sizeof(KgslDeviceWaittimestampCtxtid));
constexpr uint64_t kIoctlDrawctxtCreate = kgsl_ioc(3, 0x13, sizeof(KgslDrawctxtCreate));
constexpr uint64_t kIoctlDrawctxtDestroy = kgsl_ioc(1, 0x14, sizeof(KgslDrawctxtDestroy));
constexpr uint64_t kIoctlReadTimestampCtxtid =
    kgsl_ioc(3, 0x16, sizeof(KgslCmdstreamReadtimestampCtxtid));
constexpr uint64_t kIoctlGpuobjAlloc = kgsl_ioc(3, 0x45, sizeof(KgslGpuobjAlloc));
constexpr uint64_t kIoctlGpuobjFree = kgsl_ioc(1, 0x46, sizeof(KgslGpuobjFree));
constexpr uint64_t kIoctlGpuobjInfo = kgsl_ioc(3, 0x47, sizeof(KgslGpuobjInfo));
constexpr uint64_t kIoctlGpuobjImport = kgsl_ioc(3, 0x48, sizeof(KgslGpuobjImport));
constexpr uint64_t kIoctlGpuCommand = kgsl_ioc(3, 0x4A, sizeof(KgslGpuCommand));

static_assert(sizeof(KgslDeviceGetproperty) == 24);
static_assert(sizeof(KgslDevinfo) == 40);
static_assert(sizeof(KgslGpuobjAlloc) == 48);
static_assert(sizeof(KgslGpuobjFree) == 32);
static_assert(sizeof(KgslGpuobjInfo) == 48);
static_assert(sizeof(KgslGpuobjImport) == 32);
static_assert(sizeof(KgslCommandObject) == 32);
static_assert(sizeof(KgslCommandSyncpoint) == 24);
static_assert(sizeof(KgslGpuCommand) == 64);
static_assert(kIoctlGpuCommand == 0xC040094Aull);
static_assert(kIoctlGpuobjAlloc == 0xC0300945ull);

int kgsl_ioctl(int fd, uint64_t req, void* arg) {
  return ::ioctl(fd, static_cast<unsigned long>(req), arg);
}

// ---- state (per Linux process: one ikernel image, forked for each iOS process) -------------------

std::mutex g_lock;
bool g_enabled = false;
bool g_present = false;
std::string g_node = "/dev/kgsl-3d0";

int g_fd = -1;
int g_memfd = -1;
uint64_t g_memfd_size = 0;
uint64_t g_next_handle = 1;
uint32_t g_next_token = 1;
uint32_t g_default_ctx = 0;

struct Queue {
  uint32_t ctx = 0;
};
std::map<uint64_t, Queue> g_queues;  // queue id (1 for the default) -> KGSL context
uint64_t g_next_queue_id = 2;

struct Bo {
  uint64_t handle = 0;
  uint64_t offset = 0;      // in the BO RAM memfd
  uint64_t size = 0;        // page-aligned bytes
  uint64_t gpuaddr = 0;     // KGSL-assigned GPU VA of the imported range
  uint64_t map_iova = 0;    // what BO_MAP returns: gpuaddr, or + leading delta for imports
  bool imported = false;    // range imported from the guest (IOSurface pages), no BO RAM
  uint32_t kgsl_id = 0;     // KGSL gpuobj id
  uint32_t token = 0;       // BO_CPU_MAP token (also the map_memory type)
  void* host = nullptr;     // this process's mapping of the pages, imported by ADDR
  uint64_t guest_va = 0;    // mapping in the guest's address space (map_memory)
  bool has_meta = false;
  uint8_t meta[64] = {};
};
std::map<uint64_t, Bo> g_bos;            // handle -> BO
std::map<uint32_t, uint64_t> g_tokens;   // token -> handle

// Hardware parameters, read from KGSL once.
struct Hw {
  uint32_t chip_id = 0;
  uint32_t gmem_bytes = 0;
  uint64_t gmem_base = 0;
  uint32_t highest_bank_bit = kAdreno740HighestBankBit;
  uint32_t ubwc_mode = 0;
  uint64_t va64_size = 0;
};
Hw g_hw;

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

template <typename T>
T load_le(const std::string& s, size_t off) {
  T v{};
  if (off + sizeof(T) <= s.size()) memcpy(&v, s.data() + off, sizeof(T));
  return v;
}
template <typename T>
void put(std::vector<uint8_t>& o, const T& v) {
  const auto* b = reinterpret_cast<const uint8_t*>(&v);
  o.insert(o.end(), b, b + sizeof(T));
}

// ---- KGSL helpers (caller holds g_lock) ---------------------------------------------------------

bool prop_u32(int fd, uint32_t prop, uint32_t* out) {
  uint32_t v = 0;
  KgslDeviceGetproperty p{prop, reinterpret_cast<uint64_t>(&v), sizeof(v)};
  if (kgsl_ioctl(fd, kIoctlGetproperty, &p) != 0) return false;
  *out = v;
  return true;
}
bool prop_u64(int fd, uint32_t prop, uint64_t* out) {
  uint64_t v = 0;
  KgslDeviceGetproperty p{prop, reinterpret_cast<uint64_t>(&v), sizeof(v)};
  if (kgsl_ioctl(fd, kIoctlGetproperty, &p) != 0) return false;
  *out = v;
  return true;
}

uint32_t create_ctx(int fd) {
  KgslDrawctxtCreate c{};
  c.flags = kCtxPreamble | kCtxNoGmemAlloc | (kCtxTypeVk << kCtxTypeShift);
  if (kgsl_ioctl(fd, kIoctlDrawctxtCreate, &c) != 0) return 0;
  return c.drawctxt_id;
}

void destroy_ctx(int fd, uint32_t ctx) {
  if (!ctx) return;
  KgslDrawctxtDestroy d{ctx};
  kgsl_ioctl(fd, kIoctlDrawctxtDestroy, &d);
}

void free_bo_locked(Bo& bo) {
  if (bo.guest_va) {
    vm::release(bo.guest_va, bo.size);
    bo.guest_va = 0;
  }
  if (bo.token) {
    g_tokens.erase(bo.token);
    bo.token = 0;
  }
  if (bo.host) {
    ::munmap(bo.host, bo.size);
    bo.host = nullptr;
  }
  if (bo.kgsl_id && g_fd >= 0) {
    KgslGpuobjFree f{};
    f.id = bo.kgsl_id;
    kgsl_ioctl(g_fd, kIoctlGpuobjFree, &f);
    bo.kgsl_id = 0;
  }
}

void drop_all_locked() {
  for (auto& [h, bo] : g_bos) free_bo_locked(bo);
  g_bos.clear();
  g_tokens.clear();
  for (auto& [q, st] : g_queues) {
    if (q >= 2) destroy_ctx(g_fd, st.ctx);
  }
  g_queues.clear();
  destroy_ctx(g_fd, g_default_ctx);
  g_default_ctx = 0;
  if (g_fd >= 0) {
    ::close(g_fd);
    g_fd = -1;
  }
  if (g_memfd >= 0) {
    ::close(g_memfd);
    g_memfd = -1;
  }
  g_memfd_size = 0;
}

// Opens KGSL and reads the device parameters. g_present is the device's existence.
bool open_device_locked() {
  if (g_fd >= 0) return true;
  const int fd = ::open(g_node.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    logf("native_adreno: open %s: errno %d", g_node.c_str(), errno);
    return false;
  }
  KgslDevinfo info{};
  KgslDeviceGetproperty p{kPropDeviceInfo, reinterpret_cast<uint64_t>(&info), sizeof(info)};
  if (kgsl_ioctl(fd, kIoctlGetproperty, &p) != 0) {
    logf("native_adreno: DEVICE_GETPROPERTY(DEVICE_INFO): errno %d", errno);
    ::close(fd);
    return false;
  }
  Hw hw{};
  hw.chip_id = info.chip_id;
  hw.gmem_bytes = static_cast<uint32_t>(info.gmem_sizebytes);
  hw.gmem_base = info.gmem_gpubaseaddr;
  prop_u32(fd, kPropHighestBankBit, &hw.highest_bank_bit);
  prop_u32(fd, kPropUbwcMode, &hw.ubwc_mode);
  prop_u64(fd, kPropGpuVa64Size, &hw.va64_size);
  if (hw.chip_id != kAdreno740ChipId) {
    logf("native_adreno: chip_id 0x%08x is not Adreno 740", hw.chip_id);
    ::close(fd);
    return false;
  }
  g_hw = hw;
  g_fd = fd;
  return true;
}

uint64_t submit_locked(uint32_t queue, uint64_t wait_fence, const uint8_t* bufs, uint32_t count) {
  if (count == 0 || count > kMaxSubmitBuffers) return 0;
  uint32_t ctx = g_default_ctx;
  if (queue != 0) {
    auto q = g_queues.find(queue);
    if (q == g_queues.end()) return 0;
    ctx = q->second.ctx;
  }
  if (!ctx) {
    ctx = create_ctx(g_fd);
    if (!ctx) return 0;
    g_default_ctx = ctx;
  }

  std::vector<KgslCommandObject> cmds;
  std::vector<KgslCommandObject> objs;
  std::vector<uint64_t> seen;
  cmds.reserve(count);
  objs.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* b = bufs + static_cast<size_t>(i) * 24;
    uint64_t handle, iova, bytes;
    memcpy(&handle, b, 8);
    memcpy(&iova, b + 8, 8);
    memcpy(&bytes, b + 16, 8);
    auto it = g_bos.find(handle);
    if (it == g_bos.end()) return 0;
    Bo& bo = it->second;
    if (bytes == 0 || iova < bo.gpuaddr || iova + bytes > bo.gpuaddr + bo.size) return 0;
    KgslCommandObject c{};
    c.offset = 0;
    c.gpuaddr = iova;
    c.size = bytes;
    c.flags = kCmdlistIb;
    c.id = bo.kgsl_id;
    cmds.push_back(c);
    if (std::find(seen.begin(), seen.end(), bo.kgsl_id) == seen.end()) {
      seen.push_back(bo.kgsl_id);
      KgslCommandObject m{};
      m.offset = 0;
      m.gpuaddr = bo.gpuaddr;
      m.size = bo.size;
      m.flags = kObjlistMemobj;
      m.id = bo.kgsl_id;
      objs.push_back(m);
    }
  }

  KgslCmdSyncpointTimestamp ts{};
  KgslCommandSyncpoint sync{};
  uint32_t numsyncs = 0;
  if (wait_fence != 0) {
    ts.context_id = static_cast<uint32_t>(wait_fence >> 32);
    ts.timestamp = static_cast<uint32_t>(wait_fence & 0xFFFFFFFFu);
    if (ts.context_id == 0) ts.context_id = ctx;
    sync.priv = reinterpret_cast<uint64_t>(&ts);
    sync.size = sizeof(ts);
    sync.type = kSyncpointTimestamp;
    numsyncs = 1;
  }

  KgslGpuCommand cmd{};
  cmd.flags = 0;
  cmd.cmdlist = reinterpret_cast<uint64_t>(cmds.data());
  cmd.cmdsize = sizeof(KgslCommandObject);
  cmd.numcmds = static_cast<uint32_t>(cmds.size());
  cmd.objlist = reinterpret_cast<uint64_t>(objs.data());
  cmd.objsize = sizeof(KgslCommandObject);
  cmd.numobjs = static_cast<uint32_t>(objs.size());
  cmd.synclist = numsyncs ? reinterpret_cast<uint64_t>(&sync) : 0;
  cmd.syncsize = sizeof(KgslCommandSyncpoint);
  cmd.numsyncs = numsyncs;
  cmd.context_id = ctx;
  cmd.timestamp = 0;
  if (kgsl_ioctl(g_fd, kIoctlGpuCommand, &cmd) != 0) {
    logf("native_adreno: GPU_COMMAND: errno %d", errno);
    return 0;
  }
  return (static_cast<uint64_t>(ctx) << 32) | cmd.timestamp;
}

int32_t errno_to_ioreturn(int err) {
  switch (err) {
    case EINVAL: return kIOReturnBadArgument;
    case ENOMEM: return kIOReturnNoMemory;
    case EOPNOTSUPP: case ENOSYS: return kIOReturnUnsupported;
    case EPROTO: return kIOReturnAborted;
    case ETIMEDOUT: return kIOReturnTimeout;
    case EAGAIN: return kIOReturnNotReady;
    default: return kIOReturnError;
  }
}

}  // namespace

// ---- public API ---------------------------------------------------------------------------------

bool use(const char* node) {
  std::lock_guard<std::mutex> hold(g_lock);
  if (node && node[0]) g_node = node;
  g_enabled = true;
  g_present = open_device_locked();
  return g_present;
}

bool present() {
  std::lock_guard<std::mutex> hold(g_lock);
  return g_enabled && g_present;
}

int32_t open(uint32_t type) {
  if ((type & 0xFFFFu) != 0x4147u) return kIOReturnUnsupported;
  std::lock_guard<std::mutex> hold(g_lock);
  if (!g_enabled) return kIOReturnUnsupported;
  if (!open_device_locked()) return kIOReturnNotReady;
  return 0;
}

void close(uint32_t type) {
  (void)type;
  // Connections of one process share this process's KGSL state; it ends with exec/exit.
}

void reset() {
  std::lock_guard<std::mutex> hold(g_lock);
  drop_all_locked();
}

void before_fork() { g_lock.lock(); }

void after_fork(bool child) {
  if (child) {
    // The parent's KGSL parameters are not the child's: drop them; mappings are the vm's.
    for (auto& [h, bo] : g_bos) {
      bo.guest_va = 0;
      bo.token = 0;
      bo.host = nullptr;  // the mapping is inherited but the BO table is the parent's
    }
    g_bos.clear();
    g_tokens.clear();
    g_queues.clear();
    g_default_ctx = 0;
    if (g_fd >= 0) ::close(g_fd);
    if (g_memfd >= 0) ::close(g_memfd);
    g_fd = -1;
    g_memfd = -1;
    g_memfd_size = 0;
    g_next_handle = 1;
    g_next_token = 1;
    g_next_queue_id = 2;
  }
  g_lock.unlock();
}

int32_t map_memory(uint32_t memory_type, uint64_t* addr, uint64_t* size) {
  if (addr) *addr = 0;
  if (size) *size = 0;
  if (memory_type == kStatusPageMemType) return kIOReturnUnsupported;  // not advertised
  std::lock_guard<std::mutex> hold(g_lock);
  if (g_fd < 0 || g_memfd < 0) return kIOReturnNotReady;
  auto tit = g_tokens.find(memory_type);
  if (tit == g_tokens.end()) return kIOReturnBadArgument;
  auto bit = g_bos.find(tit->second);
  if (bit == g_bos.end()) return kIOReturnBadArgument;
  Bo& bo = bit->second;
  if (bo.guest_va == 0) {
    const uint64_t va = vm::allocate(bo.size);
    if (!va) return kIOReturnNoMemory;
    void* mapped = ::mmap(reinterpret_cast<void*>(va), bo.size, PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_FIXED, g_memfd, static_cast<off_t>(bo.offset));
    if (mapped == MAP_FAILED) {
      vm::release(va, bo.size);
      return errno_to_ioreturn(errno);
    }
    bo.guest_va = va;
  }
  if (addr) *addr = bo.guest_va;
  if (size) *size = bo.size;
  return 0;
}

void unmap_memory(uint32_t memory_type) {
  std::lock_guard<std::mutex> hold(g_lock);
  auto tit = g_tokens.find(memory_type);
  if (tit == g_tokens.end()) return;
  auto bit = g_bos.find(tit->second);
  if (bit == g_bos.end()) return;
  if (bit->second.guest_va) {
    vm::release(bit->second.guest_va, bit->second.size);
    bit->second.guest_va = 0;
  }
}

int32_t method(uint32_t selector, const std::string& struct_in, uint64_t struct_out_max,
               std::vector<uint8_t>& struct_out) {
  (void)selector;
  struct_out.clear();
  if (struct_in.size() < 8) return kIOReturnBadArgument;
  uint32_t magic = 0, m = 0;
  memcpy(&magic, struct_in.data(), 4);
  memcpy(&m, struct_in.data() + 4, 4);
  if (magic != 0x4E544E4Cu) return kIOReturnBadArgument;  // 'NTNL'
  if (m == kMethodProbe) return 0;                          // selector discovery admits any

  const uint8_t* payload = reinterpret_cast<const uint8_t*>(struct_in.data()) + 8;
  const size_t plen = struct_in.size() - 8;

  std::lock_guard<std::mutex> hold(g_lock);
  if (!g_enabled || !open_device_locked()) return kIOReturnNotReady;

  auto do_submit = [&](uint64_t queue, uint64_t wait_fence, const uint8_t* bufs,
                       uint32_t count) -> int32_t {
    if (struct_out_max < 8) return kIOReturnBadArgument;
    const uint64_t fence = submit_locked(static_cast<uint32_t>(queue), wait_fence, bufs, count);
    if (fence == 0) return kIOReturnError;
    put<uint64_t>(struct_out, fence);
    return 0;
  };

  switch (static_cast<Method>(m)) {
    case kQuery: {
      if (plen < 24 || struct_out_max < 24) return kIOReturnBadArgument;
      uint32_t abi_version = 0, input_bits = 0, output_bits = 0, flags = 0;
      uint64_t max_bo = 0;
      memcpy(&abi_version, payload, 4);
      memcpy(&input_bits, payload + 4, 4);
      memcpy(&output_bits, payload + 8, 4);
      memcpy(&flags, payload + 12, 4);
      memcpy(&max_bo, payload + 16, 8);
      if (abi_version != kAbiVersion) return kIOReturnUnsupported;
      input_bits = 48;
      output_bits = 40;
      flags = kParamsHostImport | kParamsOwnedCoherent | kParamsMemoryPressure |
              kParamsSubmitManifest | kParamsSubmitManifestFlex;
      max_bo = kMaxBoBytes;
      put<uint32_t>(struct_out, abi_version);
      put<uint32_t>(struct_out, input_bits);
      put<uint32_t>(struct_out, output_bits);
      put<uint32_t>(struct_out, flags);
      put<uint64_t>(struct_out, max_bo);
      return 0;
    }
    case kBoAlloc: {
      if (plen < 16 || struct_out_max < 8) return kIOReturnBadArgument;
      uint64_t bytes = 0;
      uint32_t align_log2 = 0, contiguous = 0;
      memcpy(&bytes, payload, 8);
      memcpy(&align_log2, payload + 8, 4);
      memcpy(&contiguous, payload + 12, 4);
      (void)contiguous;  // pages of one memfd file are not physically contiguous
      if (bytes == 0 || bytes > kMaxBoBytes) return kIOReturnBadArgument;
      const uint64_t size = align_up(bytes, 4096);
      const uint32_t l2 = align_log2 < 12 ? 12 : align_log2 > 21 ? 21 : align_log2;
      const uint64_t align = 1ull << l2;
      if (g_memfd < 0) {
        g_memfd = static_cast<int>(::syscall(SYS_memfd_create, "nm-boram", 2 /*MFD_CLOEXEC*/));
        if (g_memfd < 0) return kIOReturnNoMemory;
        g_memfd_size = 0;
      }
      const uint64_t offset = align_up(g_memfd_size, align);
      if (::ftruncate(g_memfd, static_cast<off_t>(offset + size)) != 0)
        return errno_to_ioreturn(errno);
      void* host = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, g_memfd,
                          static_cast<off_t>(offset));
      if (host == MAP_FAILED) return errno_to_ioreturn(errno);
      KgslGpuobjImportUseraddr priv{reinterpret_cast<uint64_t>(host)};
      KgslGpuobjImport imp{};
      imp.priv = reinterpret_cast<uint64_t>(&priv);
      imp.priv_len = size;
      imp.flags = kMemFlagsIocoherent | (kCacheModeWriteback << kCacheModeShift);
      imp.type = kMemTypeAddr;
      if (kgsl_ioctl(g_fd, kIoctlGpuobjImport, &imp) != 0) {
        const int e = errno;
        ::munmap(host, size);
        return errno_to_ioreturn(e);
      }
      KgslGpuobjInfo info{};
      info.id = imp.id;
      if (kgsl_ioctl(g_fd, kIoctlGpuobjInfo, &info) != 0) {
        const int e = errno;
        KgslGpuobjFree f{};
        f.id = imp.id;
        kgsl_ioctl(g_fd, kIoctlGpuobjFree, &f);
        ::munmap(host, size);
        return errno_to_ioreturn(e);
      }
      Bo bo;
      bo.handle = g_next_handle++;
      bo.offset = offset;
      bo.size = size;
      bo.gpuaddr = info.gpuaddr;
      bo.map_iova = info.gpuaddr;
      bo.kgsl_id = imp.id;
      bo.host = host;
      bo.imported = false;
      const uint64_t handle = bo.handle;
      g_bos.emplace(handle, bo);
      g_memfd_size = offset + size;
      put<uint64_t>(struct_out, handle);
      return 0;
    }
    case kBoMap: {
      if (plen < 32 || struct_out_max < 8) return kIOReturnBadArgument;
      uint64_t handle = 0, iova = 0;
      uint32_t permissions = 0, writeback = 0, shareability = 0, reserved = 0;
      memcpy(&handle, payload, 8);
      memcpy(&iova, payload + 8, 8);
      memcpy(&permissions, payload + 16, 4);
      memcpy(&writeback, payload + 20, 4);
      memcpy(&shareability, payload + 24, 4);
      memcpy(&reserved, payload + 28, 4);
      (void)writeback;
      (void)shareability;
      if (iova != 0) return kIOReturnBadArgument;  // KGSL assigns the VA at import
      if (permissions == 0) return kIOReturnBadArgument;
      auto it = g_bos.find(handle);
      if (it == g_bos.end()) return kIOReturnBadArgument;
      put<uint64_t>(struct_out, it->second.map_iova ? it->second.map_iova : it->second.gpuaddr);
      return 0;
    }
    case kBoFree: {
      if (plen < 8) return kIOReturnBadArgument;
      uint64_t handle = 0;
      memcpy(&handle, payload, 8);
      auto it = g_bos.find(handle);
      if (it == g_bos.end()) return kIOReturnBadArgument;
      free_bo_locked(it->second);
      g_bos.erase(it);
      return 0;
    }
    case kSubmit: {
      if (plen < 32 || struct_out_max < 8) return kIOReturnBadArgument;
      uint32_t count = 0;
      uint64_t queue = 0, wait_fence = 0;
      memcpy(&count, payload, 4);
      memcpy(&queue, payload + 8, 8);
      memcpy(&wait_fence, payload + 16, 8);
      if (count == 0 || count > kMaxSubmitBuffers || plen < 32 + size_t(count) * 24)
        return kIOReturnBadArgument;
      return do_submit(queue, wait_fence, payload + 32, count);
    }
    case kWaitFence: {
      if (plen < 16) return kIOReturnBadArgument;
      uint64_t fence = 0, timeout_ns = 0;
      memcpy(&fence, payload, 8);
      memcpy(&timeout_ns, payload + 8, 8);
      uint32_t ctx = static_cast<uint32_t>(fence >> 32);
      const uint32_t ts = static_cast<uint32_t>(fence & 0xFFFFFFFFu);
      if (ctx == 0) ctx = g_default_ctx;
      if (ctx == 0) return kIOReturnNotReady;
      uint64_t ms = timeout_ns / 1'000'000ull;
      if (ms == 0) ms = 1;
      if (ms > 0xFFFFFFFFull) ms = 0xFFFFFFFFull;
      KgslDeviceWaittimestampCtxtid w{ctx, ts, static_cast<uint32_t>(ms)};
      if (kgsl_ioctl(g_fd, kIoctlWaitTimestampCtxtid, &w) != 0) {
        const int e = errno;
        return e == ETIMEDOUT ? kIOReturnTimeout : errno_to_ioreturn(e);
      }
      return 0;
    }
    case kGetTimestamp: {
      if (struct_out_max < 8) return kIOReturnBadArgument;
      uint64_t ticks = 0;
      if (g_default_ctx != 0) {
        KgslCmdstreamReadtimestampCtxtid r{g_default_ctx, kTimestampRetired, 0};
        if (kgsl_ioctl(g_fd, kIoctlReadTimestampCtxtid, &r) == 0) ticks = r.timestamp;
      }
      put<uint64_t>(struct_out, ticks);
      return 0;
    }
    case kGetStatus: {
      if (struct_out_max < 16) return kIOReturnBadArgument;
      put<uint64_t>(struct_out, 0);  // faults
      put<uint64_t>(struct_out, 0);  // suspends
      return 0;
    }
    case kSetMetadata: {
      if (plen < 80) return kIOReturnBadArgument;
      uint64_t handle = 0;
      uint32_t bytes = 0, reserved = 0;
      memcpy(&handle, payload, 8);
      memcpy(&bytes, payload + 8, 4);
      memcpy(&reserved, payload + 12, 4);
      (void)reserved;
      auto it = g_bos.find(handle);
      if (it == g_bos.end()) return kIOReturnBadArgument;
      Bo& bo = it->second;
      memset(bo.meta, 0, sizeof(bo.meta));
      const size_t n = std::min<size_t>(bytes, sizeof(bo.meta));
      memcpy(bo.meta, payload + 16, n);
      bo.has_meta = true;
      return 0;
    }
    case kGetMetadata: {
      if (plen < 8 || struct_out_max < 80) return kIOReturnBadArgument;
      uint64_t handle = 0;
      memcpy(&handle, payload, 8);
      auto it = g_bos.find(handle);
      if (it == g_bos.end()) return kIOReturnBadArgument;
      const Bo& bo = it->second;
      put<uint64_t>(struct_out, handle);
      put<uint32_t>(struct_out, bo.has_meta ? 64u : 0u);
      put<uint32_t>(struct_out, 0u);
      struct_out.insert(struct_out.end(), bo.meta, bo.meta + 64);
      return 0;
    }
    case kCreateQueue: {
      if (plen < 8 || struct_out_max < 8) return kIOReturnBadArgument;
      uint32_t ctx = create_ctx(g_fd);
      if (ctx == 0) return errno_to_ioreturn(errno);
      const uint64_t qid = g_next_queue_id++;
      g_queues.emplace(qid, Queue{ctx});
      put<uint64_t>(struct_out, qid);
      return 0;
    }
    case kCloseQueue: {
      if (plen < 8) return kIOReturnBadArgument;
      uint64_t qid = 0;
      memcpy(&qid, payload, 8);
      if (qid == 0) return 0;
      auto it = g_queues.find(qid);
      if (it == g_queues.end()) return kIOReturnBadArgument;
      destroy_ctx(g_fd, it->second.ctx);
      g_queues.erase(it);
      return 0;
    }
    case kBoCpuMap: {
      if (plen < 8 || struct_out_max < 16) return kIOReturnBadArgument;
      uint64_t handle = 0;
      memcpy(&handle, payload, 8);
      auto it = g_bos.find(handle);
      if (it == g_bos.end()) return kIOReturnBadArgument;
      Bo& bo = it->second;
      if (bo.imported) return kIOReturnUnsupported;  // guest already maps those pages
      if (bo.token == 0) {
        bo.token = g_next_token++;
        if (bo.token == 0 || bo.token == kStatusPageMemType) bo.token = g_next_token++;
        g_tokens.emplace(bo.token, handle);
      }
      put<uint32_t>(struct_out, bo.token);
      put<uint32_t>(struct_out, 0);
      put<uint64_t>(struct_out, bo.size);
      return 0;
    }
    case kBoCpuUnmap: {
      if (plen < 16) return kIOReturnBadArgument;
      uint64_t handle = 0;
      uint32_t token = 0;
      memcpy(&handle, payload, 8);
      memcpy(&token, payload + 8, 4);
      auto it = g_bos.find(handle);
      if (it == g_bos.end()) return kIOReturnBadArgument;
      Bo& bo = it->second;
      if (bo.guest_va) {
        vm::release(bo.guest_va, bo.size);
        bo.guest_va = 0;
      }
      if (bo.token) g_tokens.erase(bo.token);
      bo.token = 0;
      (void)token;
      return 0;
    }
    case kGetDeviceInfo: {
      if (struct_out_max < 64) return kIOReturnBadArgument;
      put<uint32_t>(struct_out, g_hw.chip_id);
      put<uint32_t>(struct_out, g_hw.gmem_bytes ? g_hw.gmem_bytes : kAdreno740GmemBytes);
      put<uint64_t>(struct_out, g_hw.gmem_base ? g_hw.gmem_base : kAdreno740GmemBase);
      put<uint64_t>(struct_out, kAdreno740UcheTrapBase);
      put<uint64_t>(struct_out, kAdreno740VaStart);
      put<uint64_t>(struct_out, kAdreno740VaSize);
      put<uint32_t>(struct_out, g_hw.highest_bank_bit);
      put<uint32_t>(struct_out, g_hw.ubwc_mode >= 1 ? kAdreno740UbwcSwizzle : 0u);
      put<uint32_t>(struct_out, kAdreno740MacrotileMode);
      put<uint32_t>(struct_out, kAdreno740UbwcVersion);
      put<uint32_t>(struct_out, 0);  // flags
      put<uint32_t>(struct_out, 0);  // reserved
      return 0;
    }
    case kBoImport: {
      // The guest's own pages (an IOSurface's mapping, a pool block, ...) as a BO: KGSL
      // ADDR import pins this process's pages at `address` (the guest's address space is
      // this process's), covering the page holding `address` plus the bytes asked for.
      if (plen < 16 || struct_out_max < 8) return kIOReturnBadArgument;
      uint64_t address = 0, bytes = 0;
      memcpy(&address, payload, 8);
      memcpy(&bytes, payload + 8, 8);
      if (address == 0 || bytes == 0 || bytes > kMaxBoBytes) return kIOReturnBadArgument;
      const uint64_t base = address & ~4095ull;
      const uint64_t delta = address - base;
      if (delta > kMaxBoBytes || bytes > kMaxBoBytes - delta - 4096) return kIOReturnBadArgument;
      const uint64_t size = align_up(bytes + delta, 4096);
      if (vm::is_free(base, size)) return kIOReturnBadArgument;  // nothing mapped there
      KgslGpuobjImportUseraddr priv{base};
      KgslGpuobjImport imp{};
      imp.priv = reinterpret_cast<uint64_t>(&priv);
      imp.priv_len = size;
      imp.flags = kMemFlagsIocoherent | (kCacheModeWriteback << kCacheModeShift);
      imp.type = kMemTypeAddr;
      if (kgsl_ioctl(g_fd, kIoctlGpuobjImport, &imp) != 0) {
        const int e = errno;
        logf("native_adreno: BO_IMPORT 0x%llx+%llu: errno %d", static_cast<unsigned long long>(address),
             static_cast<unsigned long long>(bytes), e);
        return errno_to_ioreturn(e);
      }
      KgslGpuobjInfo info{};
      info.id = imp.id;
      if (kgsl_ioctl(g_fd, kIoctlGpuobjInfo, &info) != 0) {
        const int e = errno;
        KgslGpuobjFree f{};
        f.id = imp.id;
        kgsl_ioctl(g_fd, kIoctlGpuobjFree, &f);
        return errno_to_ioreturn(e);
      }
      Bo bo;
      bo.handle = g_next_handle++;
      bo.offset = 0;
      bo.size = size;
      bo.gpuaddr = info.gpuaddr;
      bo.map_iova = info.gpuaddr + delta;
      bo.kgsl_id = imp.id;
      bo.host = nullptr;
      bo.imported = true;
      const uint64_t handle = bo.handle;
      g_bos.emplace(handle, bo);
      put<uint64_t>(struct_out, handle);
      return 0;
    }
    case kSetPriority: {
      if (plen < 8) return kIOReturnBadArgument;
      return 0;
    }
    case kNote: {
      if (plen < 128) return kIOReturnBadArgument;
      return 0;
    }
    case kSubmitManifest: {
      // NativeAdrenoAbiSubmitManifest: base Submit (3104 B) + manifest fields/accesses.
      if (plen < 32 || struct_out_max < 8) return kIOReturnBadArgument;
      uint32_t count = 0;
      uint64_t queue = 0, wait_fence = 0;
      memcpy(&count, payload, 4);
      memcpy(&queue, payload + 8, 8);
      memcpy(&wait_fence, payload + 16, 8);
      if (count == 0 || count > kMaxSubmitBuffers || plen < 32 + size_t(count) * 24)
        return kIOReturnBadArgument;
      return do_submit(queue, wait_fence, payload + 32, count);
    }
    case kGetSurfaceGen: {
      if (plen < 8 || struct_out_max < 8) return kIOReturnBadArgument;
      put<uint64_t>(struct_out, 0);
      return 0;
    }
    case kSubmitManifestFlex: {
      if (plen < 48 || struct_out_max < 8) return kIOReturnBadArgument;
      uint32_t count = 0, accesses = 0;
      uint64_t queue = 0, wait_fence = 0;
      memcpy(&count, payload, 4);
      memcpy(&accesses, payload + 4, 4);
      memcpy(&queue, payload + 16, 8);
      memcpy(&wait_fence, payload + 24, 8);
      if (count == 0 || count > kMaxFlexBuffers) return kIOReturnBadArgument;
      if (48 + size_t(count + accesses) * 24 > 4080) return kIOReturnBadArgument;
      if (plen < 48 + size_t(count) * 24) return kIOReturnBadArgument;
      return do_submit(queue, wait_fence, payload + 48, count);
    }
    default:
      return kIOReturnUnsupported;
  }
}

}  // namespace idroid::native_adreno
