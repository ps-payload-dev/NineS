#include "remote.hpp"
#include "nineS.hpp"

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <ps5/kernel.h>
#endif

extern "C" {
extern const unsigned char remote_stager[], remote_stager_end[];
}

__asm__(".pushsection .text.remote_stager,\"ax\",@progbits\n"
        ".global remote_stager, remote_stager_end\n"
        "remote_stager:\n"
        "push %rbx\n mov %rdi,%rbx\n"
        "mov 592(%rbx),%rax\n test %rax,%rax\n jz 1f\n"
        "xor %edi,%edi\n xor %esi,%esi\n call *%rax\n"
        "cltq\n mov %rax,600(%rbx)\n movl $1,608(%rbx)\n"
        "1:\n mov (%rbx),%rax\n"
        "mov 8(%rbx),%rdi\n mov 16(%rbx),%rsi\n mov 24(%rbx),%rdx\n"
        "mov 32(%rbx),%rcx\n mov 40(%rbx),%r8\n mov 48(%rbx),%r9\n"
        "call *%rax\n mov %rax,56(%rbx)\n movl $1,64(%rbx)\n"
        "xor %eax,%eax\n pop %rbx\n ret\n"
        "remote_stager_end:\n .popsection\n");

struct RemoteCall {
  uint64_t function, args[6];
  int64_t result;
  uint32_t done, reserved;
  uint64_t thread;
  char path[remote_path_max];
  uint64_t first;
  int64_t first_result;
  uint32_t first_done, padding;
  uint64_t attr;
};

static_assert(offsetof(RemoteCall, function) == 0 &&
              offsetof(RemoteCall, args) == 8 &&
              offsetof(RemoteCall, result) == 56 &&
              offsetof(RemoteCall, done) == 64 &&
              offsetof(RemoteCall, first) == 592 &&
              offsetof(RemoteCall, first_result) == 600 &&
              offsetof(RemoteCall, first_done) == 608);

static constexpr size_t data_offset = 0x4000;
static constexpr size_t staging_size = 0x8000;
static constexpr unsigned poll_ms = 100;

static_assert(data_offset + sizeof(RemoteCall) <= staging_size);

// remote_call_with's data goes right after the call record.
static constexpr size_t blob_offset =
    (data_offset + sizeof(RemoteCall) + 15) & ~static_cast<size_t>(15);

struct RemoteBlob {
  void *data;
  size_t size;
};

enum class Spawn { Failed, Started, Unknown };

#ifdef __PROSPERO__

// Takes the place of a function the game calls all the time: the first call
// starts remote_stager on a thread of its own, and every call goes on to the
// real function. It is copied together with remote_stager.
__asm__(".pushsection .text.remote_trigger,\"ax\",@progbits\n"
        ".global remote_trigger, remote_trigger_end\n"
        "remote_trigger:\n"
        ".Lremote_trigger:\n"
        "push %rdi\n push %rsi\n push %rdx\n push %rcx\n"
        "push %r8\n push %r9\n push %rbx\n push %rbp\n"
        "mov %rsp,%rbp\n and $-16,%rsp\n"
        "lea .Lremote_trigger+0x1c0(%rip),%rbx\n"
        "xor %eax,%eax\n mov $1,%ecx\n"
        "lock cmpxchg %ecx,(%rbx)\n jne 2f\n"
        "lea 16(%rbx),%rdi\n xor %esi,%esi\n"
        "lea .Lremote_trigger+0x100(%rip),%rdx\n"
        "lea 64(%rbx),%rcx\n"
        "call *24(%rbx)\n mov %eax,8(%rbx)\n"
        "test %eax,%eax\n jnz 1f\n"
        "mov 16(%rbx),%rdi\n call *32(%rbx)\n"
        "1:\n movl $1,4(%rbx)\n"
        "2:\n mov %rbp,%rsp\n"
        "pop %rbp\n pop %rbx\n pop %r9\n pop %r8\n"
        "pop %rcx\n pop %rdx\n pop %rsi\n pop %rdi\n"
        "jmp *.Lremote_trigger+0x1c0+40(%rip)\n"
        "remote_trigger_end:\n .popsection\n");

extern "C" const uint8_t remote_trigger[], remote_trigger_end[];

struct RoomTrigger {
  uint32_t claimed, started, failed, busy;
  uint64_t thread, create, detach, original, reserved[2];
};

struct RoomBlock {
  uint8_t trigger[0x100], stager[0xc0];
  RoomTrigger start;
  RemoteCall call;
};

static_assert(offsetof(RoomBlock, stager) == 0x100 &&
              offsetof(RoomBlock, start) == 0x1c0 &&
              offsetof(RoomBlock, call) == 0x200 &&
              offsetof(RoomTrigger, started) == 4 &&
              offsetof(RoomTrigger, failed) == 8 &&
              offsetof(RoomTrigger, thread) == 16 &&
              offsetof(RoomTrigger, create) == 24 &&
              offsetof(RoomTrigger, detach) == 32 &&
              offsetof(RoomTrigger, original) == 40 &&
              sizeof(RoomBlock) <= game_room_size);

static constexpr uintptr_t room_page = 0x4000;
static constexpr unsigned room_start_ms = 5000;
static constexpr unsigned room_poll_ms = 5;

#endif

uint64_t monotonic_ms() {
  timespec now{};

  clock_gettime(CLOCK_MONOTONIC, &now);

  return static_cast<uint64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

static bool call_ok(pid_t pid, intptr_t function, const uint64_t args[6]) {
  intptr_t result = -1;

  return function && !pt_call(pid, function, args, &result) &&
         static_cast<int>(result) == 0;
}

static bool size_stack(pid_t pid, uint64_t attr, size_t stack) {
  const uint64_t init[6] = {attr};
  const uint64_t resize[6] = {attr, stack};

  if (!call_ok(pid, pt_resolve(pid, "pthread_attr_init"), init))
    return false;

  if (call_ok(pid, pt_resolve(pid, "pthread_attr_setstacksize"), resize))
    return true;

  call_ok(pid, pt_resolve(pid, "pthread_attr_destroy"), init);

  return false;
}

static Spawn create_worker(pid_t pid, intptr_t create, uintptr_t staging,
                           uint64_t attr) {
  const uint64_t data = staging + data_offset;
  const uint64_t args[6] = {data + offsetof(RemoteCall, thread), attr, staging,
                            data};
  intptr_t created = -1;

  if (pt_call(pid, create, args, &created))
    return Spawn::Unknown;

  return static_cast<int>(created) == 0 ? Spawn::Started : Spawn::Failed;
}

static Spawn spawn_worker(pid_t pid, uintptr_t staging, size_t stack) {
  const intptr_t create = pt_resolve(pid, "pthread_create");

  if (!create)
    return Spawn::Failed;

  const uint64_t attr = staging + data_offset + offsetof(RemoteCall, attr);

  if (!stack || !size_stack(pid, attr, stack))
    return create_worker(pid, create, staging, 0);

  Spawn spawned = create_worker(pid, create, staging, attr);
  const uint64_t release[6] = {attr};

  call_ok(pid, pt_resolve(pid, "pthread_attr_destroy"), release);

  return spawned == Spawn::Failed ? create_worker(pid, create, staging, 0)
                                  : spawned;
}

static bool join_worker(pid_t pid, uint64_t thread) {
  const intptr_t join = pt_resolve(pid, "pthread_join");
  const uint64_t args[6] = {thread};
  intptr_t joined = -1;

  return join && !pt_call(pid, join, args, &joined) &&
         static_cast<int>(joined) == 0;
}

static bool write_staging(pid_t pid, uintptr_t staging,
                          const RemoteCall &call) {
  const size_t code_size = remote_stager_end - remote_stager;

  return code_size < data_offset &&
         !pt_copyin(pid, remote_stager, staging, code_size) &&
         !pt_copyin(pid, &call, staging + data_offset, sizeof(call));
}

intptr_t map_executable(pid_t pid, size_t size) {
#ifdef __PROSPERO__
  const intptr_t mapped = pt_mmap(pid, 0, size, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

  if (mapped <= 0)
    return 0;

  if (kernel_mprotect(pid, mapped, size, PROT_READ | PROT_WRITE | PROT_EXEC)) {
    pt_munmap(pid, mapped, size);

    return 0;
  }

  return mapped;
#else
  return pt_mmap(pid, 0, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
}

static uintptr_t start_remote_call(pid_t pid, uintptr_t function,
                                   const uint64_t args[6], const char *path,
                                   uintptr_t before, size_t stack = 0,
                                   const RemoteBlob *blob = nullptr) {
  if (pid <= 0 || !function || (path && strlen(path) >= remote_path_max) ||
      (blob && blob->size > staging_size - blob_offset))
    return 0;

  Attachment target(pid);

  if (!target.held)
    return 0;

  const intptr_t mapped = map_executable(pid, staging_size);

  if (mapped <= 0)
    return 0;

  const uintptr_t staging = mapped;
  RemoteCall call{};

  call.function = function;
  call.first = before;
  memcpy(call.args, args, sizeof(call.args));

  if (blob)
    for (uint64_t &arg : call.args)
      if (arg >= remote_blob && arg - remote_blob <= blob->size)
        arg = staging + blob_offset + (arg - remote_blob);

  if (path) {
    strcpy(call.path, path);
    call.args[0] = staging + data_offset + offsetof(RemoteCall, path);
  }

  if (!write_staging(pid, staging, call) ||
      (blob && blob->size &&
       pt_copyin(pid, blob->data, staging + blob_offset, blob->size)) ||
      spawn_worker(pid, staging, stack) == Spawn::Failed) {
    pt_munmap(pid, staging, staging_size);
    return 0;
  }

  return staging;
}

static int finish_remote_call(pid_t pid, uintptr_t staging, int64_t &result,
                              RemoteBefore *before,
                              const RemoteBlob *blob = nullptr) {
  Attachment target(pid);

  if (!target.held)
    return -1;

  RemoteCall call{};

  if (pt_copyout(pid, staging + data_offset, &call, sizeof(call)))
    return -1;

  if (!call.done)
    return 0;

  if (!join_worker(pid, call.thread))
    return -1;

  result = call.result;

  if (before)
    *before = {call.first_done != 0, call.first_result};

  if (blob && blob->size)
    pt_copyout(pid, staging + blob_offset, blob->data, blob->size);

  pt_munmap(pid, staging, staging_size);

  return 1;
}

static RemoteState run_remote_call(pid_t pid, uintptr_t function,
                                   const uint64_t args[6], const char *path,
                                   uintptr_t before, unsigned timeout_ms,
                                   int64_t &result, RemoteBefore *ran,
                                   const RemoteBlob *blob) {
  const uintptr_t staging =
      start_remote_call(pid, function, args, path, before, 0, blob);

  if (!staging)
    return RemoteState::Failed;

  const uint64_t deadline = monotonic_ms() + timeout_ms;

  for (;;) {
    const int finished = finish_remote_call(pid, staging, result, ran, blob);

    if (finished)
      return finished > 0 ? RemoteState::Done : RemoteState::Failed;

    if (monotonic_ms() >= deadline)
      return RemoteState::TimedOut;

    usleep(poll_ms * 1000);
  }
}

#ifdef __PROSPERO__

// A lookup can miss while the game maps memory, so both of these try again.
static int room_protection(pid_t pid, uintptr_t page) {
  int protection = -1;

  for (int attempt = 0; attempt < 100 && protection < 0; ++attempt)
    protection = kernel_get_vmem_protection(pid, page, room_page);

  return protection;
}

static bool room_protect(pid_t pid, uintptr_t page, int protection) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    if (kernel_get_vmem_protection(pid, page, room_page) == protection)
      return true;

    kernel_mprotect(pid, page, room_page, protection);

    if (attempt >= 20)
      usleep(1000);
  }

  return false;
}

bool open_room(pid_t pid, uintptr_t address) {
  const uintptr_t page = address & ~(room_page - 1);
  const int protection = room_protection(pid, page);

  return protection >= 0 && room_protect(pid, page, protection | PROT_EXEC);
}

static bool room_point(pid_t pid, const GameRoom &room, uint64_t address) {
  bool written = true;

  for (uintptr_t slot : room.slots)
    written = !kernel_proc_copyin(pid, &address, slot, sizeof(address)) &&
              written;

  return written;
}

// Fills `block` for the next call. False when the room holds anything but
// zeroes or an earlier call that is done, or when the game is still starting:
// until its imports are linked the slots hold addresses inside the game itself,
// and putting such a value back would undo the linking.
static bool room_ready(pid_t pid, const GameRoom &room, RoomBlock &block) {
  static const RoomBlock clear{};
  RoomBlock now{};
  dynlib_obj_t game{};
  uint64_t original = 0;

  if (kernel_dynlib_obj(pid, 0, &game) || !game.mapbase)
    return false;

  if (remote_trigger_end - remote_trigger > (ptrdiff_t)sizeof(block.trigger) ||
      remote_stager_end - remote_stager > (ptrdiff_t)sizeof(block.stager))
    return false;

  memcpy(block.trigger, remote_trigger, remote_trigger_end - remote_trigger);
  memcpy(block.stager, remote_stager, remote_stager_end - remote_stager);

  if (kernel_proc_copyout(pid, room.at, &now, sizeof(now)) ||
      (memcmp(&now, &clear, sizeof(now)) &&
       (memcmp(&now, &block, offsetof(RoomBlock, start)) ||
        (now.start.busy && !now.call.done))))
    return false;

  for (uintptr_t slot : room.slots) {
    uint64_t value = 0;

    if (kernel_proc_copyout(pid, slot, &value, sizeof(value)) ||
        value < game.mapbase + game.mapsize || (original && value != original))
      return false;

    original = value;
  }

  block.start.claimed = 1;
  block.start.busy = 1;
  block.start.create = pt_resolve(pid, "pthread_create");
  block.start.detach = pt_resolve(pid, "pthread_detach");
  block.start.original = original;

  return original && block.start.create && block.start.detach;
}

static RemoteState call_in_room(pid_t pid, const GameRoom &room,
                                RoomBlock &block, unsigned timeout_ms,
                                int64_t &result, RemoteBefore *ran) {
  const uintptr_t page = room.at & ~(room_page - 1);
  const uintptr_t start = room.at + offsetof(RoomBlock, start);
  const uintptr_t call = room.at + offsetof(RoomBlock, call);
  const int protection = room_protection(pid, page);
  const uint32_t open = 0, closed = 1;
  const uint64_t deadline = monotonic_ms() + timeout_ms;
  const uint64_t start_deadline =
      monotonic_ms() + (timeout_ms < room_start_ms ? timeout_ms : room_start_ms);
  RoomTrigger state = block.start;

  if (protection < 0 ||
      kernel_proc_copyin(pid, &block, room.at, sizeof(block)) ||
      !room_protect(pid, page, protection | PROT_EXEC)) {
    log_line("Unable to prepare the call in process %d\n", pid);
    kernel_proc_copyin(pid, &open, start + offsetof(RoomTrigger, busy),
                       sizeof(open));
    return RemoteState::Failed;
  }

  bool alive = room_point(pid, room, room.at) &&
               !kernel_proc_copyin(pid, &open, start, sizeof(open));

  while (alive && !state.started && monotonic_ms() < start_deadline) {
    usleep(room_poll_ms * 1000);
    alive = !kernel_proc_copyout(pid, start, &state, sizeof(state));
  }

  // The game may still take the call while it is being withdrawn, so look
  // again after its own function is back.
  if (!state.started)
    kernel_proc_copyin(pid, &closed, start, sizeof(closed));

  room_point(pid, room, block.start.original);

  if (alive && !state.started) {
    usleep(poll_ms * 1000);
    alive = !kernel_proc_copyout(pid, start, &state, sizeof(state));
  }

  RemoteState outcome = RemoteState::Failed;

  if (alive && state.started && !state.failed) {
    outcome = RemoteState::TimedOut;

    do {
      if (kernel_proc_copyout(pid, call, &block.call, sizeof(block.call))) {
        outcome = RemoteState::Failed;
        break;
      }

      if (block.call.done) {
        outcome = RemoteState::Done;
        break;
      }

      usleep(room_poll_ms * 1000);
    } while (monotonic_ms() < deadline);
  } else if (alive) {
    log_line("Process %d did not start the call: started %u, result %u\n", pid,
             state.started, state.failed);
  }

  if (outcome == RemoteState::Done) {
    result = block.call.result;

    if (ran)
      *ran = {block.call.first_done != 0, block.call.first_result};
  }

  // A call that is still running keeps the room.
  if (outcome != RemoteState::TimedOut) {
    kernel_proc_copyin(pid, &open, start + offsetof(RoomTrigger, busy),
                       sizeof(open));
    usleep(poll_ms * 1000);
    room_protect(pid, page, protection);
  }

  return outcome;
}

#endif

#ifdef __PROSPERO__

static int call_attached(void *context, intptr_t function,
                         const uint64_t args[6], intptr_t *result) {
  const Attachment &target = *static_cast<const Attachment *>(context);
  int64_t value = 0;

  if (target.room.call)
    return target.room.call(function, args, *result) ? 0 : -1;

  if (remote_call(target.pid, static_cast<uintptr_t>(function), args, nullptr,
                  0, remote_timeout_ms, value, nullptr,
                  target.room) != RemoteState::Done)
    return -1;

  *result = value;

  return 0;
}

#endif

Attachment::Attachment(pid_t target, const GameRoom &game_room)
    : pid(target), room(game_room), held(true) {
#ifdef __PROSPERO__
  if (room.usable()) {
    pt_set_caller(pid, call_attached, this);
    return;
  }
#endif

  held = !pt_attach(pid);
}

Attachment::~Attachment() {
#ifdef __PROSPERO__
  if (room.usable()) {
    pt_set_caller(pid, nullptr, nullptr);
    return;
  }
#endif

  if (held && pt_detach(pid, 0)) {
    log_line("Unable to detach from process %d\n", pid);
    kill(pid, SIGCONT);
  }
}

RemoteState remote_call(pid_t pid, uintptr_t function, const uint64_t args[6],
                        const char *path, uintptr_t before, unsigned timeout_ms,
                        int64_t &result, RemoteBefore *ran,
                        [[maybe_unused]] const GameRoom &room) {
#ifdef __PROSPERO__
  if (room.at && !room.slots.empty()) {
    RoomBlock block{};

    block.call.function = function;
    block.call.first = before;
    memcpy(block.call.args, args, sizeof(block.call.args));

    if (path) {
      if (strlen(path) >= remote_path_max)
        return RemoteState::Failed;

      strcpy(block.call.path, path);
      block.call.args[0] = room.at + offsetof(RoomBlock, call) +
                           offsetof(RemoteCall, path);
    }

    if (room_ready(pid, room, block))
      return call_in_room(pid, room, block, timeout_ms, result, ran);

    log_line("Process %d is not ready for a call\n", pid);

    return RemoteState::Failed;
  }
#endif

  return run_remote_call(pid, function, args, path, before, timeout_ms, result,
                         ran, nullptr);
}

RemoteState remote_call_with(pid_t pid, uintptr_t function,
                             const uint64_t args[6], const char *path,
                             void *data, size_t size, unsigned timeout_ms,
                             int64_t &result, uintptr_t before,
                             RemoteBefore *ran) {
  const RemoteBlob blob{data, size};

  return run_remote_call(pid, function, args, path, before, timeout_ms, result,
                         ran, &blob);
}

bool remote_spawn(pid_t pid, uintptr_t function, const uint64_t args[6],
                  size_t stack) {
  return start_remote_call(pid, function, args, nullptr, 0, stack) != 0;
}
