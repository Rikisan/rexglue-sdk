/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay & Rien Gupta, 2026 - Adapted for ReXGlue runtime (POSIX + macOS)
 */

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <string>

#include <fcntl.h>

#if REX_PLATFORM_MAC
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#endif  // REX_PLATFORM_MAC

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/utils.h>
#include <rex/platform.h>
#include <rex/string.h>

// macOS off_t is 64-bit with no *64 large-file variants; Linux keeps the
// explicit *64 forms for legacy 32-bit off_t distributions.
#if defined(__APPLE__)
#define rex_mmap64 mmap
#define rex_ftruncate64 ftruncate
#else
#define rex_mmap64 mmap64
#define rex_ftruncate64 ftruncate64
#endif

#if REX_PLATFORM_LINUX && !REX_PLATFORM_ANDROID
#include <linux/fs.h>  // PROCMAP_QUERY (Linux 6.11+)
#include <sys/ioctl.h>
#endif

#if REX_PLATFORM_ANDROID
#include <string.h>

#include <dlfcn.h>
#include <sys/ioctl.h>

#include <linux/ashmem.h>

// TODO(tomc): Android or maybe na. idk
// #include "xenia/base/main_android.h"
#endif

namespace rex {
namespace memory {

// Convert a filesystem path to a valid shm_open name (must start with /, no other slashes).
// macOS enforces a 31-character total limit, so long names are folded from the full path rather
// than only the filename. This keeps equal filenames in different directories distinct.
static std::string MakeShmName(const std::filesystem::path& path) {
  std::string name = path.string();
  for (char& c : name) {
    if (c == '/') {
      c = '_';
    }
  }
  if (name.empty() || name[0] != '/') {
    name.insert(name.begin(), '/');
  }
#if REX_PLATFORM_MAC
  if (name.size() > 30) {
    const std::size_t h = std::hash<std::string>{}(name);
    char hash_buf[24];
    std::snprintf(hash_buf, sizeof(hash_buf), "/%016zx", h);
    name = hash_buf;
  }
#endif
  return name;
}

#if REX_PLATFORM_ANDROID
// May be null if no dynamically loaded functions are required.
static void* libandroid_;
// API 26+.
static int (*android_ASharedMemory_create_)(const char* name, size_t size);

void AndroidInitialize() {
  if (rex::GetAndroidApiLevel() >= 26) {
    libandroid_ = dlopen("libandroid.so", RTLD_NOW);
    assert_not_null(libandroid_);
    if (libandroid_) {
      android_ASharedMemory_create_ = reinterpret_cast<decltype(android_ASharedMemory_create_)>(
          dlsym(libandroid_, "ASharedMemory_create"));
      assert_not_null(android_ASharedMemory_create_);
    }
  }
}

void AndroidShutdown() {
  android_ASharedMemory_create_ = nullptr;
  if (libandroid_) {
    dlclose(libandroid_);
    libandroid_ = nullptr;
  }
}
#endif

size_t page_size() {
  return getpagesize();
}
size_t allocation_granularity() {
  return page_size();
}

uint32_t ToPosixProtectFlags(PageAccess access) {
  switch (access) {
    case PageAccess::kNoAccess:
      return PROT_NONE;
    case PageAccess::kReadOnly:
      return PROT_READ;
    case PageAccess::kReadWrite:
      return PROT_READ | PROT_WRITE;
    case PageAccess::kExecuteReadOnly:
      return PROT_READ | PROT_EXEC;
    case PageAccess::kExecuteReadWrite:
      return PROT_READ | PROT_WRITE | PROT_EXEC;
    default:
      assert_unhandled_case(access);
      return PROT_NONE;
  }
}

bool IsWritableExecutableMemorySupported() {
#if REX_PLATFORM_MAC
  // macOS enforces W^X on Apple Silicon. Shared file mappings cannot be both
  // writable and executable. The code cache must use separate RW and RX views.
  return false;
#else
  return true;
#endif
}

// TODO(tomc): this needs to go somewhere else. we should utilize the platform namespace more.
#if REX_PLATFORM_LINUX
namespace {

struct LinuxMapEntry {
  uintptr_t start = 0;
  uintptr_t end = 0;
  char perms[5] = {};
};

// Parse a line from /proc/self/maps into a LinuxMapEntry
static bool ParseProcMapsLine(const std::string& line, LinuxMapEntry& out) {
  out = LinuxMapEntry{};
  unsigned long long start = 0, end = 0;
  char perms[5] = {};
  const int matched = std::sscanf(line.c_str(), "%llx-%llx %4s", &start, &end, perms);
  if (matched < 3)
    return false;
  out.start = static_cast<uintptr_t>(start);
  out.end = static_cast<uintptr_t>(end);
  std::memcpy(out.perms, perms, sizeof(out.perms));
  return out.start < out.end;
}

#ifdef PROCMAP_QUERY
// Looks up the mapping containing the address with the PROCMAP_QUERY ioctl
// (Linux 6.11+): one lookup rather than reading and parsing all of
// /proc/self/maps, which has thousands of lines once guest memory is watched
// page by page, and which the access violation handler queries on every write
// watch fault while holding the global critical region. Returns 1 if found, 0 if
// the address is not mapped, -1 if the kernel lacks the ioctl.
static int QueryMapEntry(uintptr_t addr, LinuxMapEntry& out_entry) {
  static std::atomic<bool> unsupported{false};
  if (unsupported.load(std::memory_order_relaxed)) {
    return -1;
  }
  // One descriptor per thread: concurrent queries never share one.
  struct MapsFile {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    ~MapsFile() {
      if (fd >= 0) {
        close(fd);
      }
    }
  };
  thread_local MapsFile maps;
  if (maps.fd < 0) {
    return -1;
  }
  procmap_query query = {};
  query.size = sizeof(query);
  query.query_addr = addr;
  if (ioctl(maps.fd, PROCMAP_QUERY, &query) != 0) {
    if (errno == ENOENT) {
      return 0;
    }
    if (errno == ENOTTY) {
      unsupported.store(true, std::memory_order_relaxed);
    }
    return -1;
  }
  out_entry = LinuxMapEntry{};
  out_entry.start = uintptr_t(query.vma_start);
  out_entry.end = uintptr_t(query.vma_end);
  out_entry.perms[0] = (query.vma_flags & PROCMAP_QUERY_VMA_READABLE) ? 'r' : '-';
  out_entry.perms[1] = (query.vma_flags & PROCMAP_QUERY_VMA_WRITABLE) ? 'w' : '-';
  out_entry.perms[2] = (query.vma_flags & PROCMAP_QUERY_VMA_EXECUTABLE) ? 'x' : '-';
  out_entry.perms[3] = (query.vma_flags & PROCMAP_QUERY_VMA_SHARED) ? 's' : 'p';
  return 1;
}
#endif  // PROCMAP_QUERY

// Convert /proc/self/maps permission chars to PageAccess
static PageAccess PermsToPageAccess(const char perms[5]) {
  const bool r = perms[0] == 'r';
  const bool w = perms[1] == 'w';
  const bool x = perms[2] == 'x';

  if (!r && !w && !x)
    return PageAccess::kNoAccess;
  if (x)
    return w ? PageAccess::kExecuteReadWrite : PageAccess::kExecuteReadOnly;
  return w ? PageAccess::kReadWrite : PageAccess::kReadOnly;
}

static PageAccess ProtToPageAccess(int prot) {
  const char perms[5] = {(prot & PROT_READ) ? 'r' : '-', (prot & PROT_WRITE) ? 'w' : '-',
                         (prot & PROT_EXEC) ? 'x' : '-', 'p', 0};
  return PermsToPageAccess(perms);
}

// The mappings as of the last read of /proc/self/maps, for kernels without PROCMAP_QUERY: the
// access violation handler queries on every write watch fault, and reading the file then costs
// about 0.55 ms (30 FPS on a Steam Deck, issue #523). The calls below keep it up to date; a lookup
// that misses reads the file again, which also picks up mappings made elsewhere. Empty until a
// lookup needs it, so kernels with the ioctl pay only for taking the lock.
struct MapsRange {
  uintptr_t end = 0;
  PageAccess access = PageAccess::kNoAccess;
};

struct MapsCache {
  std::mutex mutex;
  std::map<uintptr_t, MapsRange> ranges;
};

static MapsCache& Maps() {
  static MapsCache* cache = new MapsCache;
  return *cache;
}

static void ReadMaps(MapsCache& cache) {
  cache.ranges.clear();
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (maps.is_open() && std::getline(maps, line)) {
    LinuxMapEntry e;
    if (ParseProcMapsLine(line, e)) {
      cache.ranges[e.start] = {e.end, PermsToPageAccess(e.perms)};
    }
  }
}

static std::map<uintptr_t, MapsRange>::iterator FindCached(MapsCache& cache, uintptr_t addr) {
  auto it = cache.ranges.upper_bound(addr);
  if (it == cache.ranges.begin()) {
    return cache.ranges.end();
  }
  --it;
  return it->second.end > addr ? it : cache.ranges.end();
}

// Cuts the range around `pos` there. Returns the first range at or after `pos`.
static std::map<uintptr_t, MapsRange>::iterator SplitAt(MapsCache& cache, uintptr_t pos) {
  auto it = FindCached(cache, pos);
  if (it == cache.ranges.end()) {
    return cache.ranges.lower_bound(pos);
  }
  if (it->first == pos) {
    return it;
  }
  const MapsRange right = it->second;
  it->second.end = pos;
  return cache.ranges.emplace(pos, right).first;
}

static void NoteUnmapped(void* base_address, size_t length) {
  MapsCache& cache = Maps();
  std::lock_guard<std::mutex> lock(cache.mutex);
  if (cache.ranges.empty()) {
    return;
  }
  const uintptr_t start = reinterpret_cast<uintptr_t>(base_address);
  auto first = SplitAt(cache, start);
  auto last = SplitAt(cache, start + length);
  cache.ranges.erase(first, last);
}

static void NoteAccess(void* base_address, size_t length, int prot) {
  MapsCache& cache = Maps();
  std::lock_guard<std::mutex> lock(cache.mutex);
  if (cache.ranges.empty()) {
    return;
  }
  const uintptr_t start = reinterpret_cast<uintptr_t>(base_address);
  uintptr_t end = start + length;
  const PageAccess access = ProtToPageAccess(prot);
  auto first = SplitAt(cache, start);
  auto last = SplitAt(cache, end);
  cache.ranges.erase(first, last);
  // Joined with its neighbours, or the map grows a range per watched page.
  uintptr_t begin = start;
  auto next = cache.ranges.lower_bound(end);
  if (next != cache.ranges.end() && next->first == end && next->second.access == access) {
    end = next->second.end;
    next = cache.ranges.erase(next);
  }
  if (next != cache.ranges.begin()) {
    auto previous = std::prev(next);
    if (previous->second.end == begin && previous->second.access == access) {
      previous->second.end = end;
      return;
    }
  }
  cache.ranges[begin] = {end, access};
}

static void ForgetMaps() {
  MapsCache& cache = Maps();
  std::lock_guard<std::mutex> lock(cache.mutex);
  cache.ranges.clear();
}

// Finds the mapping that contains the given address: where it ends, and its access.
static bool FindMapping(void* address, uintptr_t& out_end, PageAccess& out_access) {
  const uintptr_t addr = reinterpret_cast<uintptr_t>(address);
#ifdef PROCMAP_QUERY
  LinuxMapEntry entry;
  int queried = QueryMapEntry(addr, entry);
  if (queried > 0) {
    out_end = entry.end;
    out_access = PermsToPageAccess(entry.perms);
  }
  if (queried >= 0) {
    return queried != 0;
  }
#endif  // PROCMAP_QUERY
  MapsCache& cache = Maps();
  std::lock_guard<std::mutex> lock(cache.mutex);
  auto it = FindCached(cache, addr);
  if (it == cache.ranges.end()) {
    ReadMaps(cache);
    it = FindCached(cache, addr);
    if (it == cache.ranges.end()) {
      return false;
    }
  }
  out_end = it->second.end;
  out_access = it->second.access;
  return true;
}

}  // namespace
#else
static void NoteUnmapped(void*, size_t) {}
static void NoteAccess(void*, size_t, int) {}
static void ForgetMaps() {}
#endif  // REX_PLATFORM_LINUX

void* AllocFixed(void* base_address, size_t length, AllocationType allocation_type,
                 PageAccess access) {
  // Emulates Windows VirtualAlloc behavior:
  // - Reserve: create PROT_NONE mapping to hold address space
  // - Commit on existing reservation: mprotect to enable access (EEXIST path)
  // - New allocation: mmap with MAP_FIXED_NOREPLACE (never silently replace)
  const uint32_t prot_requested = ToPosixProtectFlags(access);

  // Determine initial protection based on allocation type
  int prot_initial = 0;
  switch (allocation_type) {
    case AllocationType::kReserve:
      prot_initial = PROT_NONE;
      break;
    case AllocationType::kCommit:
    case AllocationType::kReserveCommit:
    default:
      prot_initial = static_cast<int>(prot_requested);
      break;
  }

    // On macOS, MAP_FIXED_NOREPLACE is unavailable. kCommit on a pre-reserved
    // range uses mprotect to avoid clobbering the existing reservation. Do not
    // widen sub-host-page requests here - higher-level guest heaps must reconcile
    // all guest permissions sharing a host page first.
#if REX_PLATFORM_MAC
  if (base_address != nullptr && allocation_type == AllocationType::kCommit) {
    const size_t host_page = page_size();
    const uintptr_t address = reinterpret_cast<uintptr_t>(base_address);
    if ((address % host_page) != 0 || (length % host_page) != 0) {
      return nullptr;
    }
    if (mprotect(base_address, length, static_cast<int>(prot_requested)) == 0) {
      return base_address;
    }
    return nullptr;
  }
#endif

  int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#if REX_PLATFORM_MAC
  if (access == PageAccess::kExecuteReadWrite || access == PageAccess::kExecuteReadOnly) {
    flags |= MAP_JIT;
  }
  if (base_address) {
    flags |= MAP_FIXED;
  }
#elif defined(MAP_FIXED_NOREPLACE)
  if (base_address) {
    flags |= MAP_FIXED_NOREPLACE;
  }
#else
  if (base_address) {
    flags |= MAP_FIXED;
  }
#endif

  void* result = mmap(base_address, length, prot_initial, flags, -1, 0);
#if defined(MAP_FIXED_NOREPLACE) && REX_PLATFORM_LINUX
  // Kernels before 4.17 ignore MAP_FIXED_NOREPLACE and place the mapping elsewhere instead of
  // failing with EEXIST, so a commit on a reservation would silently land at another address.
  if (result != MAP_FAILED && base_address && result != base_address) {
    munmap(result, length);
    result = MAP_FAILED;
    errno = EEXIST;
  }
#endif
  if (result != MAP_FAILED) {
    NoteAccess(result, length, prot_initial);
    return result;
  }
#if defined(MAP_FIXED_NOREPLACE) && REX_PLATFORM_LINUX
  // Handle EEXIST: address already has a mapping (e.g., from prior Reserve)
  // This is the "commit on existing reservation" path
  if (errno == EEXIST && base_address &&
      (allocation_type == AllocationType::kCommit ||
       allocation_type == AllocationType::kReserveCommit)) {
    // mprotect fails with ENOMEM unless the whole range is mapped, which is the check this
    // needs. Checking the range in /proc/self/maps first cost every such commit a read of the
    // whole file.
    if (mprotect(base_address, length, static_cast<int>(prot_requested)) == 0) {
      NoteAccess(base_address, length, static_cast<int>(prot_requested));
      return base_address;
    }
  }
#endif

  return nullptr;
}

bool DeallocFixed(void* base_address, size_t length, DeallocationType deallocation_type) {
  switch (deallocation_type) {
    case DeallocationType::kDecommit: {
      // Decommit: remove access first, then release physical pages
      if (mprotect(base_address, length, PROT_NONE) != 0) {
        return false;
      }
      NoteAccess(base_address, length, PROT_NONE);
#if defined(MADV_DONTNEED)
      (void)madvise(base_address, length, MADV_DONTNEED);
#endif
      return true;
    }
    case DeallocationType::kRelease: {
      const bool unmapped = munmap(base_address, length) == 0;
      if (unmapped) {
        NoteUnmapped(base_address, length);
      } else {
        ForgetMaps();
      }
      return unmapped;
    }
    default:
      // how we get here? :(
      assert_always();
      return false;
  }
}

bool Protect(void* base_address, size_t length, PageAccess access, PageAccess* out_old_access) {
  if (out_old_access) {
    *out_old_access = PageAccess::kNoAccess;
  }

  // VirtualProtect takes any address in the first page; mprotect refuses an unaligned one.
  const uintptr_t host_page = page_size();
  const uintptr_t unaligned = reinterpret_cast<uintptr_t>(base_address);
  const uintptr_t aligned = unaligned & ~(host_page - 1);
  length = (length + (unaligned - aligned) + host_page - 1) & ~(host_page - 1);
  base_address = reinterpret_cast<void*>(aligned);

#if REX_PLATFORM_MAC
  // mprotect doesn't report the previous protection. Query the Mach region
  // before changing it so this matches VirtualProtect's out parameter.
  if (out_old_access) {
    size_t old_region_length = 0;
    QueryProtect(base_address, old_region_length, *out_old_access);
  }
#elif REX_PLATFORM_LINUX
  // NOTE(tomc): we may want to look at doing this differently. it should work for now
  //             but there is a TOCTOU window between reading and changing.
  //             This really shouldn't be an issue since VirtualProtect on Windows isn't truly
  //             atomic in a mutli-threaded process either, but it's something to be aware of.
  // Query old access before changing, if the caller needs it
  if (out_old_access) {
    uintptr_t end = 0;
    PageAccess old_access;
    if (FindMapping(base_address, end, old_access)) {
      *out_old_access = old_access;
    }
  }
#endif

  uint32_t prot = ToPosixProtectFlags(access);
  int ret = mprotect(base_address, length, prot);
  if (ret != 0) {
    REXSYS_ERROR("mprotect({}, 0x{:X}, {}) failed: {} ({})", base_address, length, prot,
                 strerror(errno), errno);
  } else {
    NoteAccess(base_address, length, static_cast<int>(prot));
  }
  return ret == 0;
}

bool QueryProtect(void* base_address, size_t& length, PageAccess& access_out) {
#if REX_PLATFORM_MAC
  mach_vm_address_t address = reinterpret_cast<mach_vm_address_t>(base_address);
  mach_vm_size_t region_size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object_name;

  kern_return_t kr =
      mach_vm_region(mach_task_self(), &address, &region_size, VM_REGION_BASIC_INFO_64,
                     reinterpret_cast<vm_region_info_t>(&info), &info_count, &object_name);
  if (kr != KERN_SUCCESS) {
    return false;
  }
  if (address > reinterpret_cast<mach_vm_address_t>(base_address)) {
    return false;
  }

  length = static_cast<size_t>((address + region_size) -
                               reinterpret_cast<mach_vm_address_t>(base_address));

  if ((info.protection & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)) ==
      (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)) {
    access_out = PageAccess::kExecuteReadWrite;
  } else if ((info.protection & (VM_PROT_READ | VM_PROT_EXECUTE)) ==
             (VM_PROT_READ | VM_PROT_EXECUTE)) {
    access_out = PageAccess::kExecuteReadOnly;
  } else if ((info.protection & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE)) {
    access_out = PageAccess::kReadWrite;
  } else if (info.protection & VM_PROT_READ) {
    access_out = PageAccess::kReadOnly;
  } else {
    access_out = PageAccess::kNoAccess;
  }
  return true;
#elif !REX_PLATFORM_LINUX
  access_out = PageAccess::kNoAccess;
  length = 0;
  return false;
#else
  access_out = PageAccess::kNoAccess;
  length = 0;

  uintptr_t end = 0;
  PageAccess access = PageAccess::kNoAccess;
  if (!FindMapping(base_address, end, access)) {
    return false;
  }

  length = static_cast<size_t>(end - reinterpret_cast<uintptr_t>(base_address));
  access_out = access;

  return true;
#endif
}

FileMappingHandle CreateFileMappingHandle(const std::filesystem::path& path, size_t length,
                                          PageAccess access, bool commit) {
#if REX_PLATFORM_ANDROID
  // TODO(Triang3l): Check if memfd can be used instead on API 30+.
  if (android_ASharedMemory_create_) {
    int sharedmem_fd = android_ASharedMemory_create_(path.c_str(), length);
    return sharedmem_fd >= 0 ? static_cast<FileMappingHandle>(sharedmem_fd)
                             : kFileMappingHandleInvalid;
  }

  // Use /dev/ashmem on API versions below 26, which added ASharedMemory.
  // /dev/ashmem was disabled on API 29 for apps targeting it.
  // https://chromium.googlesource.com/chromium/src/+/master/third_party/ashmem/ashmem-dev.c
  int ashmem_fd = open("/" ASHMEM_NAME_DEF, O_RDWR);
  if (ashmem_fd < 0) {
    return kFileMappingHandleInvalid;
  }
  char ashmem_name[ASHMEM_NAME_LEN];
  strlcpy(ashmem_name, path.c_str(), rex::countof(ashmem_name));
  if (ioctl(ashmem_fd, ASHMEM_SET_NAME, ashmem_name) < 0 ||
      ioctl(ashmem_fd, ASHMEM_SET_SIZE, length) < 0) {
    close(ashmem_fd);
    return kFileMappingHandleInvalid;
  }
  return static_cast<FileMappingHandle>(ashmem_fd);
#else
  int oflag;
  switch (access) {
    case PageAccess::kNoAccess:
      oflag = 0;
      break;
    case PageAccess::kReadOnly:
    case PageAccess::kExecuteReadOnly:
      oflag = O_RDONLY;
      break;
    case PageAccess::kReadWrite:
    case PageAccess::kExecuteReadWrite:
      oflag = O_RDWR;
      break;
    default:
      assert_always();
      return kFileMappingHandleInvalid;
  }
  oflag |= O_CREAT;
  auto full_path = MakeShmName(path);
  int ret = shm_open(full_path.c_str(), oflag, 0777);
  if (ret < 0) {
    return kFileMappingHandleInvalid;
  }
  if (rex_ftruncate64(ret, static_cast<off_t>(length)) != 0) {
    close(ret);
    shm_unlink(full_path.c_str());
    return kFileMappingHandleInvalid;
  }
  // Views are mapped from the descriptor, never reopened by name, so drop the
  // name now: the object then lives exactly as long as the process, and a
  // killed or crashed run cannot leave gigabytes behind in /dev/shm.
  shm_unlink(full_path.c_str());
  return static_cast<FileMappingHandle>(ret);
#endif
}

void CloseFileMappingHandle(FileMappingHandle handle, const std::filesystem::path& path) {
  close(static_cast<int>(handle));
#if !REX_PLATFORM_ANDROID
  auto full_path = MakeShmName(path);
  shm_unlink(full_path.c_str());
#endif
}

void* MapFileView(FileMappingHandle handle, void* base_address, size_t length, PageAccess access,
                  size_t file_offset) {
  // file_offset must be page-aligned
  const size_t page = page_size();
  if (file_offset % page != 0) {
    return nullptr;
  }

  int flags = MAP_SHARED;

  // For file views, we need MAP_FIXED to replace existing reservations.
  // The emulator reserves address space first, then maps file views into it.
  // MAP_FIXED_NOREPLACE would fail with EEXIST in this case.
  if (base_address) {
    flags |= MAP_FIXED;
  }

  uint32_t prot = ToPosixProtectFlags(access);
  void* result = rex_mmap64(base_address, length, prot, flags, static_cast<int>(handle),
                            static_cast<off_t>(file_offset));
  if (result == MAP_FAILED) {
    return nullptr;
  }

  // Verify we got the address we asked for
  if (base_address && result != base_address) {
    munmap(result, length);
    return nullptr;
  }

  NoteAccess(result, length, static_cast<int>(prot));
  return result;
}

bool UnmapFileView(FileMappingHandle handle, void* base_address, size_t length) {
  const bool unmapped = munmap(base_address, length) == 0;
  if (unmapped) {
    NoteUnmapped(base_address, length);
  } else {
    ForgetMaps();
  }
  return unmapped;
}

bool MapFileViewTakesPageOffsets() {
  return true;  // the allocation granularity is the page size
}

}  // namespace memory
}  // namespace rex
