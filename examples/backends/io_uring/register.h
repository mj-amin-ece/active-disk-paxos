#pragma once

#include "backends/registry.h"
#include "io_uring/backend.h"

/*
 * The registration of the io_uring example backend: the one call a program makes before its first `Commpass::init`
 * to have `IO_URING` in the process table. The core has no list to edit.
 */

namespace examples::uring {

/**
 * Enters the io_uring backend into `table` under `IO_URING`, after whatever is there (AUTO never picks it).
 * \throws `LogicError` (`bad-argument`) when `Registry::add` refuses the entry: a sealed table, or a second
 * registration.
 */
inline void register_io_uring(commpass::backends::Registry &table) {
  table.add(Backend::registry_entry());
}

}  // namespace examples::uring
