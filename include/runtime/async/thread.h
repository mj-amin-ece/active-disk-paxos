#pragma once

#include <cstddef>
#include <initializer_list>
#include <sched.h>
#include <vector>

/*
 * The calling thread's cores (layer 8, runtime): the pinning and the query a program uses, over `system::CPU`. The
 * run prologue of the facade pins through `system::Placement`, not through these. A failure throws
 * `EnvironmentError` (`isolation`); none is swallowed. The thread wrapper is this namespace: there is no `Thread`
 * class.
 */

namespace commpass::async::this_thread {

/**
 * Pin the calling thread to `cores`.
 * \throws `EnvironmentError` (`isolation`) when the kernel refuses the set (a core the host does not have, an empty
 * set); the message is "Failed to set thread affinity".
 */
void assign_cores(const cpu_set_t &cores);

/** Pin the calling thread to a list of core numbers: the same call, with the same throw. */
void assign_cores(std::initializer_list<std::size_t> cores);

/** The cores the calling thread may run on. \throws `EnvironmentError` (`isolation`) when the kernel refuses the
 * query; the message is "Failed to get thread affinity". */
std::vector<std::size_t> get_cores();

}  // namespace commpass::async::this_thread
