#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <sys/types.h>
#include <vector>

void set_logger(void (*sink)(const char *line));

enum class ElfError { None, Invalid, Crt, Load, Relocate, Unresolved };

struct ElfMap {
  bool crt = false;
  const char *const *modules = nullptr;
  unsigned module_count = 0;
  void (*module)(const char *name, bool found, unsigned handle) = nullptr;
  void (*unresolved)(const char *symbol, unsigned searched) = nullptr;
  void (*protect)(uintptr_t offset, size_t size, int prot) = nullptr;
  unsigned imports = 0, unresolved_count = 0, searched = 0, routed = 0;
  intptr_t base = 0, support = 0, stop = 0;
  size_t size = 0, support_size = 0;
  const char *route_error = nullptr, *route_call = nullptr;
  unsigned route_read = 0;
  int route_errno = 0;
  ElfError error = ElfError::None;
};

bool elf_valid(const void *elf, size_t size);

bool elf_self_linking(const void *elf, size_t size);

uintptr_t map_elf(pid_t pid, const void *elf, size_t size, ElfMap &map);

struct ElfImage {
  pid_t pid = 0;
  intptr_t base = 0, support = 0, stager = 0, data = 0, stop = 0;
  size_t size = 0, support_size = 0, stager_size = 0, data_size = 0;
};

// Unused memory at the end of a game's own data, and the places that hold the
// address of one function the game calls all the time. With these a call is
// started by the game itself and the game keeps running. Without them it is
// stopped with ptrace, and some PS5 games stop loading data after that.
// Whoever already holds the game can set `call` instead, which runs
// function(args) there and gives false when the call did not finish.
struct GameRoom {
  uintptr_t at = 0;
  std::vector<uintptr_t> slots;
  std::function<bool(intptr_t function, const uint64_t args[6],
                     intptr_t &result)>
      call;

  bool usable() const { return call || (at && !slots.empty()); }
};

// Opens a process for the pt_* calls of the thread that creates it. With room
// they run through the game and it is never stopped, otherwise it stays stopped
// with ptrace until this is destroyed.
struct Attachment {
  pid_t pid;
  GameRoom room;
  bool held;

  explicit Attachment(pid_t target, const GameRoom &game_room = {});
  ~Attachment();

  Attachment(const Attachment &) = delete;
  Attachment &operator=(const Attachment &) = delete;
};

bool inject_elf(pid_t pid, const void *elf, size_t size, bool jailbreak = true,
                ElfImage *image = nullptr, const GameRoom &room = {});

bool inject_elf(pid_t pid, const void *elf, bool jailbreak) = delete;

bool unload_elf(const ElfImage &image, unsigned timeout_ms = 5000);

#ifdef __ORBIS__

struct proc_creds {
  pid_t pid;
  uint32_t uid[3], gid[2];
  uint8_t caps[16];
  uint64_t proc_type;
  intptr_t prison, currdir, rootdir, jaildir;
};

#endif

#ifdef __PROSPERO__

#define PTRACE_AUTHID 0x4800000000010003
#define UCRED_SIZE 0x200

struct proc_creds {
  uint8_t ucred[UCRED_SIZE];
  intptr_t original_rootdir;
};

// The rights the console checks when a game loads one of its own modules. The
// startup code of an SDK ELF changes them for the whole process, and the next
// module the game loads is then refused. inject_elf puts them back by itself,
// unless room.call is set: then whoever holds the game does it, after the ELFs
// have started and before the game goes on.
struct GameRights {
  pid_t pid;
  uint8_t caps[16], attrs[32];
  bool saved;

  explicit GameRights(pid_t target);

  bool restore() const;
};

#endif

uintptr_t set_proc_authid(uintptr_t new_authid);

struct proc_creds *jailbreak_process(pid_t pid);

struct proc_creds *elevate_process(pid_t pid);

bool jail_process(pid_t pid, struct proc_creds *old_creds);

void release_creds(struct proc_creds *creds);

enum class PluginFailure {
  None,
  BadPath,
  NoLoader,
  NoThread,
  TimedOut,
  Rejected
};

struct PluginCall {
  bool done;
  bool entered;
  int result;
  PluginFailure failure;
};

constexpr size_t game_room_size = 0x480;

#ifdef __PROSPERO__
// Lets a game run code from the page of its own data that holds `address`.
bool open_room(pid_t pid, uintptr_t address);
#endif

constexpr unsigned remote_timeout_ms = 10000;

bool plugin_loaded(pid_t pid, const char *path);

#ifdef __PROSPERO__
void plugin_text_readable(pid_t pid, uint32_t handle, const char *path);
#endif

PluginCall load_plugin(pid_t pid, const char *path,
                       unsigned timeout_ms = remote_timeout_ms,
                       const GameRoom &room = {});

PluginCall unload_plugin(pid_t pid, const char *path,
                         unsigned timeout_ms = remote_timeout_ms,
                         const GameRoom &room = {});

PluginCall load_module(pid_t pid, const char *path,
                       unsigned timeout_ms = remote_timeout_ms,
                       const GameRoom &room = {});

PluginCall unload_module(pid_t pid, uint32_t handle,
                         unsigned timeout_ms = remote_timeout_ms,
                         const GameRoom &room = {});

constexpr size_t proc_name_max = 32;
constexpr size_t module_name_max = 128;

struct ProcInfo {
  pid_t pid;
  char name[proc_name_max];
  char thread_name[proc_name_max];
};

struct ModuleInfo {
  uint32_t handle;
  uintptr_t base, entry, init, fini;
  char name[module_name_max];
};

std::vector<ProcInfo> list_procs();

pid_t find_proc_by_name(const char *name);

bool get_proc_by_pid(pid_t pid, ProcInfo &info);

bool get_module_handle(pid_t pid, const char *module_name,
                       ModuleInfo *info = nullptr);

std::vector<ModuleInfo> list_proc_modules(pid_t pid);
