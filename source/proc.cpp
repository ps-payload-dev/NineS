#include "nineS.hpp"
#include "remote.hpp"

#include <cstdint>
#include <cstring>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>
#include <vector>

#ifdef __ORBIS__
#include <ps4/kernel.h>
#endif

#ifdef __PROSPERO__
#include <ps5/kernel.h>
#endif

static constexpr int zombie_state = 5;

static void copy_text(char *out, size_t size, const char *text, size_t limit) {
  size_t length = strnlen(text, limit);

  if (length >= size)
    length = size - 1;

  memcpy(out, text, length);
  out[length] = '\0';
}

static std::vector<ProcInfo> query_procs(int what, int arg) {
  int mib[] = {CTL_KERN, KERN_PROC, what, arg};
  size_t size = 0;

  if (sysctl(mib, 4, nullptr, &size, nullptr, 0))
    return {};

  std::vector<uint8_t> buffer(size + sizeof(kinfo_proc) * 16);

  size = buffer.size();

  if (sysctl(mib, 4, buffer.data(), &size, nullptr, 0))
    return {};

  std::vector<ProcInfo> list;

  for (size_t offset = 0; offset + sizeof(kinfo_proc) <= size;) {
    const auto *ki =
        reinterpret_cast<const kinfo_proc *>(buffer.data() + offset);
    const size_t record =
        ki->ki_structsize > 0 ? static_cast<size_t>(ki->ki_structsize) : 0;

    if (record < sizeof(kinfo_proc) || record > size - offset)
      break;

    if (ki->ki_stat != zombie_state) {
      ProcInfo info{};

      info.pid = ki->ki_pid;
      copy_text(info.name, sizeof(info.name), ki->ki_comm, sizeof(ki->ki_comm));
      copy_text(info.thread_name, sizeof(info.thread_name), ki->ki_tdname,
                sizeof(ki->ki_tdname));
      list.push_back(info);
    }

    offset += record;
  }

  return list;
}

std::vector<ProcInfo> list_procs() { return query_procs(KERN_PROC_PROC, 0); }

pid_t find_proc_by_name(const char *name) {
  if (!name || !*name)
    return -1;

  for (const ProcInfo &proc : query_procs(KERN_PROC_PROC, 0)) {
#ifdef __ORBIS__
    if (!strcmp(proc.name, name) || !strcmp(proc.thread_name, name))
#else
    if (!strcmp(proc.name, name))
#endif
      return proc.pid;
  }

  return -1;
}

bool get_proc_by_pid(pid_t pid, ProcInfo &info) {
  if (pid <= 0)
    return false;

  for (const ProcInfo &proc : query_procs(KERN_PROC_PID, pid)) {
    if (proc.pid == pid) {
      info = proc;
      return true;
    }
  }

  return false;
}

static constexpr uintptr_t main_module_base = 0x400000;

static void read_module(pid_t pid, uint32_t handle, ModuleInfo &info) {
  info.handle = handle;
  info.base = static_cast<uintptr_t>(kernel_dynlib_mapbase_addr(pid, handle));
  info.entry = static_cast<uintptr_t>(kernel_dynlib_entry_addr(pid, handle));
  info.init = static_cast<uintptr_t>(kernel_dynlib_init_addr(pid, handle));
  info.fini = static_cast<uintptr_t>(kernel_dynlib_fini_addr(pid, handle));

  if (!handle && !info.base && info.init >= main_module_base)
    info.base = main_module_base;
}

bool get_module_handle(pid_t pid, const char *module_name, ModuleInfo *info) {
  uint32_t handle = 0;

  if (pid <= 0 || !module_name || !*module_name ||
      kernel_dynlib_handle(pid, module_name, &handle))
    return false;

  if (info) {
    *info = {};
    read_module(pid, handle, *info);
    copy_text(info->name, sizeof(info->name), module_name, module_name_max);
  }

  return true;
}

static constexpr size_t path_max = 256;

// Reads a kernel string one copy per page: up to the end of the page it
// starts on, then on into the next only if no NUL turned up, so a read never
// touches a page past the one the string ends on. Paths fit one copy almost
// always, where 8-byte pieces took a dozen.
static bool read_text(uintptr_t address, char *out, size_t size) {
  constexpr uintptr_t page = 0x1000;
  size_t length = 0;

  while (length + 1 < size) {
    const uintptr_t at = address + length;
    size_t chunk = page - (at & (page - 1));

    if (chunk > size - 1 - length)
      chunk = size - 1 - length;

    if (kernel_copyout(at, out + length, chunk))
      break;

    const size_t found = strnlen(out + length, chunk);

    length += found;

    if (found < chunk)
      break;
  }

  out[length] = '\0';

  return length > 0;
}

static constexpr size_t module_limit = 1024;
static constexpr uintptr_t kernel_space = 0xffff800000000000ull;

// Both consoles: on PS5 retail firmware refuses sys_dl_get_list for any
// process but the caller, and on PS4 probing handles misses modules loaded
// at handles outside the ranges probed (plugins, for one). So read the
// process's module list straight from kernel memory: the first word of
// proc->p_dynlib is the first loaded object and the first word of each
// object is the next one. This is the list the SDK's kernel_dynlib_* helpers
// search; reading each object once here avoids a full walk per field.
static std::vector<ModuleInfo> walk_dynlib(pid_t pid) {
  std::vector<ModuleInfo> list;
  const unsigned long kproc = kernel_get_proc(pid);
  unsigned long kaddr = 0;

  if (!kproc ||
      kernel_copyout(kproc + KERNEL_OFFSET_PROC_P_DYNLIB, &kaddr,
                     sizeof(kaddr)) ||
      kaddr < kernel_space)
    return list;

  for (size_t seen = 0; seen < module_limit; ++seen) {
    if (kernel_copyout(kaddr, &kaddr, sizeof(kaddr)) || kaddr < kernel_space)
      break;

    dynlib_obj_t object;
    char path[path_max];

    if (kernel_copyout(kaddr, &object, sizeof(object)))
      break;

    if (!object.path || !read_text(object.path, path, sizeof(path)))
      continue;

    ModuleInfo info{};

    info.handle = static_cast<uint32_t>(object.handle);
    info.base = static_cast<uintptr_t>(object.mapbase);
    info.entry = static_cast<uintptr_t>(object.entry);
    info.init = static_cast<uintptr_t>(object.init);
    info.fini = static_cast<uintptr_t>(object.fini);

    if (!info.handle && !info.base && info.init >= main_module_base)
      info.base = main_module_base;

    copy_text(info.name, sizeof(info.name), file_name(path), sizeof(path));
    list.push_back(info);
  }

  return list;
}

#ifdef __ORBIS__

static constexpr uint32_t probe_count = 0x100;
static constexpr uint32_t low_handles = 0x80;
static constexpr uint32_t high_handles = 0x2000;

std::vector<ModuleInfo> list_proc_modules(pid_t pid) {
  std::vector<ModuleInfo> list;

  if (pid <= 0)
    return list;

  list = walk_dynlib(pid);

  if (!list.empty())
    return list;

  for (uint32_t index = 0; index < probe_count; ++index) {
    const uint32_t handle =
        index < low_handles ? index : high_handles + index - low_handles;
    dynlib_obj_t object;
    char path[path_max];

    if (kernel_dynlib_obj(pid, handle, &object) || !object.path ||
        !read_text(object.path, path, sizeof(path)))
      continue;

    ModuleInfo info{};

    read_module(pid, handle, info);
    copy_text(info.name, sizeof(info.name), file_name(path), sizeof(path));
    list.push_back(info);
  }

  return list;
}

#endif

#ifdef __PROSPERO__

static constexpr int sys_dl_get_list = 0x217;
static constexpr int sys_dl_get_info = 0x218;
static constexpr size_t dl_info_size = 4096;
static constexpr size_t dl_info_name_max = 128;

std::vector<ModuleInfo> list_proc_modules(pid_t pid) {
  std::vector<ModuleInfo> list;
  size_t count = 0;

  if (pid <= 0)
    return list;

  list = walk_dynlib(pid);

  if (!list.empty())
    return list;

  syscall(sys_dl_get_list, static_cast<long>(pid), nullptr, 0L, &count);

  if (!count || count > module_limit)
    return list;

  std::vector<uint64_t> handles(count);

  syscall(sys_dl_get_list, static_cast<long>(pid), handles.data(),
          handles.size(), &count);

  if (count > handles.size())
    count = handles.size();

  for (size_t index = 0; index < count; ++index) {
    alignas(8) uint8_t raw[dl_info_size] = {};

    if (syscall(sys_dl_get_info, static_cast<long>(pid), handles[index], raw) <
        0)
      continue;

    ModuleInfo info{};

    read_module(pid, static_cast<uint32_t>(handles[index]), info);
    copy_text(info.name, sizeof(info.name), reinterpret_cast<const char *>(raw),
              dl_info_name_max);
    list.push_back(info);
  }

  return list;
}

#endif
