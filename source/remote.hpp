#pragma once

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <sys/types.h>

extern "C" {
#include "ptrace.h"
}

constexpr size_t remote_path_max = 512;

#ifdef __PROSPERO__
struct proc_creds *elevate_process(pid_t pid);
#endif

void log_line(const char *format, ...) __attribute__((format(printf, 1, 2)));

struct Attachment {
  pid_t pid;
  bool held;

  explicit Attachment(pid_t target) : pid(target), held(!pt_attach(target)) {}

  ~Attachment() {
    if (held && pt_detach(pid, 0)) {
      log_line("Unable to detach from process %d\n", pid);
      kill(pid, SIGCONT);
    }
  }

  Attachment(const Attachment &) = delete;
  Attachment &operator=(const Attachment &) = delete;
};

struct RemoteBefore {
  bool ran;
  int64_t result;
};

enum class RemoteState { Done, Failed, TimedOut };

inline const char *file_name(const char *path) {
  const char *name = path;

  for (const char *at = path; *at; ++at)
    if (*at == '/')
      name = at + 1;

  return name;
}

uint64_t monotonic_ms();

intptr_t map_executable(pid_t pid, size_t size);

void log_line(const char *format, ...) __attribute__((format(printf, 1, 2)));

RemoteState remote_call(pid_t pid, uintptr_t function, const uint64_t args[6],
                        const char *path, uintptr_t before, unsigned timeout_ms,
                        int64_t &result, RemoteBefore *ran = nullptr);

// Stands in for the address of the data remote_call_with stages: an argument
// equal to remote_blob + n becomes the address n bytes into the copy. No user
// address is non-canonical like this one.
constexpr uint64_t remote_blob = 0x7ead000000000000ull;

// remote_call with `size` bytes of `data` copied into the staging block it
// maps anyway, so passing a buffer costs no extra ptrace calls (each one stops
// the process's main thread, which may be in the middle of a syscall). `data`
// gets the copy's contents back when the call is done, so the callee can
// leave results in it. Fails when `size` does not fit beside the call.
// `before` and `ran` work as in remote_call.
RemoteState remote_call_with(pid_t pid, uintptr_t function,
                             const uint64_t args[6], const char *path,
                             void *data, size_t size, unsigned timeout_ms,
                             int64_t &result, uintptr_t before = 0,
                             RemoteBefore *ran = nullptr);

bool remote_spawn(pid_t pid, uintptr_t function, const uint64_t args[6],
                  size_t stack = 0);
