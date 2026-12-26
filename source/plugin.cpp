#include "nineS.hpp"
#include "remote.hpp"

#include <cstdint>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>

#ifdef __ORBIS__
#include <ps4/kernel.h>
#endif

#ifdef __PROSPERO__
#include <ps5/kernel.h>
#endif

#include "ptrace.h"

static uint32_t module_handle(pid_t pid, const char *path) {
  uint32_t handle = 0;

  if (kernel_dynlib_handle(pid, file_name(path), &handle))
    return 0;

  return handle;
}

static bool usable(pid_t pid, const char *path) {
  return pid > 0 && path && *path && strlen(path) < remote_path_max;
}

static PluginFailure failure_of(RemoteState state) {
  return state == RemoteState::TimedOut ? PluginFailure::TimedOut
                                        : PluginFailure::NoThread;
}

static unsigned remaining(uint64_t deadline) {
  const uint64_t now = monotonic_ms();

  return now >= deadline ? 0 : static_cast<unsigned>(deadline - now);
}

bool plugin_loaded(pid_t pid, const char *path) {
  return usable(pid, path) && module_handle(pid, path) != 0;
}

#ifdef __PROSPERO__
void plugin_text_readable(pid_t pid, uint32_t handle, const char *path) {
  dynlib_obj_t module{};

  if (kernel_dynlib_obj(pid, handle, &module) || !module.mapbase)
    return;

  const int fd = open(path, O_RDONLY);

  if (fd < 0)
    return;

  static const uint8_t self_magic[] = {0x4f, 0x15, 0x3d, 0x1d};
  uint8_t self_header[0x20]{};
  off_t base = 0;

  if (pread(fd, self_header, sizeof(self_header), 0) == sizeof(self_header) &&
      !memcmp(self_header, self_magic, sizeof(self_magic))) {
    uint16_t entries = 0;

    memcpy(&entries, self_header + 0x18, sizeof(entries));
    base = 0x20 + entries * 0x20;
  }

  Elf64_Ehdr header{};
  Elf64_Phdr segment{};

  if (pread(fd, &header, sizeof(header), base) == sizeof(header) &&
      !memcmp(header.e_ident, ELFMAG, SELFMAG) &&
      header.e_phentsize == sizeof(segment)) {
    for (unsigned i = 0; i < header.e_phnum; i++) {
      if (pread(fd, &segment, sizeof(segment),
                base + header.e_phoff + i * sizeof(segment)) != sizeof(segment))
        break;

      if (segment.p_type != PT_LOAD || !(segment.p_flags & PF_X) ||
          (segment.p_flags & PF_R))
        continue;

      const uint64_t start = segment.p_vaddr & ~0x3fffull;
      const uint64_t end =
          (segment.p_vaddr + segment.p_memsz + 0x3fff) & ~0x3fffull;

      if (end > start && end <= module.mapsize)
        kernel_mprotect(pid, module.mapbase + start, end - start,
                        PROT_READ | PROT_EXEC);
    }
  }

  close(fd);
}
#endif

PluginCall load_plugin(pid_t pid, const char *path, unsigned timeout_ms,
                       const GameRoom &room) {
  PluginCall call{};

  if (!usable(pid, path)) {
    call.failure = PluginFailure::BadPath;
    return call;
  }

  if (module_handle(pid, path)) {
    call.done = true;
    return call;
  }

  const uint64_t deadline = monotonic_ms() + timeout_ms;
  const intptr_t loader = pt_resolve(pid, "sceKernelLoadStartModule");

  if (!loader) {
    call.failure = PluginFailure::NoLoader;
    return call;
  }

  const uint64_t args[6]{};
  int64_t result = 0;
  RemoteState state =
      remote_call(pid, loader, args, path, 0, remaining(deadline), result,
                  nullptr, room);

  if (state != RemoteState::Done) {
    call.failure = failure_of(state);
    return call;
  }

  const int32_t handle = static_cast<int32_t>(result);

  if (handle <= 0) {
    call.result = handle;
    call.failure = PluginFailure::Rejected;
    return call;
  }

  call.done = true;

#ifdef __PROSPERO__
  plugin_text_readable(pid, static_cast<uint32_t>(handle), path);
#endif

  const intptr_t entry =
      kernel_dynlib_dlsym(pid, static_cast<uint32_t>(handle), "plugin_load");

  if (entry <= 0)
    return call;

  state =
      remote_call(pid, entry, args, nullptr, 0, remaining(deadline), result,
                  nullptr, room);

  if (state != RemoteState::Done) {
    call.failure = failure_of(state);
    return call;
  }

  call.entered = true;
  call.result = static_cast<int32_t>(result);

  return call;
}

PluginCall unload_plugin(pid_t pid, const char *path, unsigned timeout_ms,
                         const GameRoom &room) {
  PluginCall call{};

  if (!usable(pid, path)) {
    call.failure = PluginFailure::BadPath;
    return call;
  }

  const uint32_t handle = module_handle(pid, path);

  if (!handle) {
    call.done = true;
    return call;
  }

  const intptr_t stop = pt_resolve(pid, "sceKernelStopUnloadModule");

  if (!stop) {
    call.failure = PluginFailure::NoLoader;
    return call;
  }

  const intptr_t entry = kernel_dynlib_dlsym(pid, handle, "plugin_unload");
  const uint64_t args[6] = {handle};
  int64_t result = 0;
  RemoteBefore before{};
  const RemoteState state = remote_call(
      pid, stop, args, nullptr, entry > 0 ? static_cast<uintptr_t>(entry) : 0,
      timeout_ms, result, &before, room);

  if (state != RemoteState::Done) {
    call.failure = failure_of(state);
    return call;
  }

  call.entered = before.ran;
  call.result = static_cast<int32_t>(before.result);
  call.done = static_cast<int32_t>(result) == 0;

  if (!call.done)
    call.failure = PluginFailure::Rejected;

  return call;
}

PluginCall load_module(pid_t pid, const char *path, unsigned timeout_ms,
                       const GameRoom &room) {
  PluginCall call{};

  if (!usable(pid, path)) {
    call.failure = PluginFailure::BadPath;
    return call;
  }

  const intptr_t loader = pt_resolve(pid, "sceKernelLoadStartModule");

  if (!loader) {
    call.failure = PluginFailure::NoLoader;
    return call;
  }

  const uint64_t args[6]{};
  int64_t result = 0;
  const RemoteState state =
      remote_call(pid, loader, args, path, 0, timeout_ms, result, nullptr,
                  room);

  if (state != RemoteState::Done) {
    call.failure = failure_of(state);
    return call;
  }

  call.result = static_cast<int32_t>(result);
  call.done = call.result > 0;

  if (!call.done)
    call.failure = PluginFailure::Rejected;

  return call;
}

PluginCall unload_module(pid_t pid, uint32_t handle, unsigned timeout_ms,
                         const GameRoom &room) {
  PluginCall call{};

  if (pid <= 0 || !handle) {
    call.failure = PluginFailure::BadPath;
    return call;
  }

  const intptr_t stop = pt_resolve(pid, "sceKernelStopUnloadModule");

  if (!stop) {
    call.failure = PluginFailure::NoLoader;
    return call;
  }

  const uint64_t args[6] = {handle};
  int64_t result = 0;
  const RemoteState state =
      remote_call(pid, stop, args, nullptr, 0, timeout_ms, result, nullptr,
                  room);

  if (state != RemoteState::Done) {
    call.failure = failure_of(state);
    return call;
  }

  call.result = static_cast<int32_t>(result);
  call.done = call.result == 0;

  if (!call.done)
    call.failure = PluginFailure::Rejected;

  return call;
}
