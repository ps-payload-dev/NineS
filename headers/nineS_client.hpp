#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/mman.h>
#include <unistd.h>

#include "nineS.hpp"

inline bool nines_unload_local(const ElfImage &image) {
  if (image.pid != getpid() || !image.base || !image.size)
    return false;

  if (image.stop)
    reinterpret_cast<void (*)()>(image.stop)();

  bool unmapped = !munmap(reinterpret_cast<void *>(image.base), image.size);

  const struct {
    intptr_t address;
    size_t length;
  } extras[] = {{image.support, image.support_size},
                {image.stager, image.stager_size},
                {image.data, image.data_size}};

  for (const auto &extra : extras)
    if (extra.address && extra.length)
      unmapped =
          !munmap(reinterpret_cast<void *>(extra.address), extra.length) &&
          unmapped;

  return unmapped;
}
