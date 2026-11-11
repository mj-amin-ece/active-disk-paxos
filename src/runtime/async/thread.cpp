#include "runtime/async/thread.h"

#include "system/cpu/cpu.h"

/*
 * The three thread functions (layer 8, runtime). Each is one call into `system::CPU`, which throws when the kernel
 * refuses the affinity call.
 */

namespace commpass::async {

void this_thread::assign_cores(const cpu_set_t &cores) {
  system::CPU::pin_this_thread(cores);
}

void this_thread::assign_cores(std::initializer_list<std::size_t> cores) {
  system::CPU::pin_this_thread(system::CPU::make_cpuset(cores));
}

std::vector<std::size_t> this_thread::get_cores() {
  return system::CPU::this_thread_cores();
}
}  // namespace commpass::async
