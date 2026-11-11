#include "xdp/attach_mode.h"

#include "utils/error.h"

#include <bpf/libbpf.h>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fmt/format.h>
#include <fstream>
#include <linux/capability.h>
#include <map>
#include <memory>
#include <mutex>
#include <net/if.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

/*
 * The support probe (layer 6, xdp). It attaches and detaches the probe program in each mode, retries a busy
 * interface and caches the result per interface for the process. The capability check is here too.
 */

namespace commpass::xdp {

namespace {
#include "xdp/probe_elf.inc"  // PROBE_ELF: the probe program compiled from src/xdp/probe.c at build time

// The retry of a busy interface. A program already attached refuses every mode with EBUSY or EEXIST. Two processes
// starting on one host probe the same interface at the same instant, and each holds its probe program for
// microseconds: a transient busy. It is retried for a second (BUSY_ATTEMPTS, BUSY_PAUSE in the header), and the
// dispatcher's attach waits the same window. A program that stays for the whole window is a holder, such as another
// process's dispatcher. The interface then has XDP support, but this process cannot have the interface.
}  // namespace

std::string busy_interface_message(int ifindex, unsigned holder) {
  std::array<char, IF_NAMESIZE> name{};
  return fmt::format(
      "an XDP program (id {}) is already attached to {} (ifindex {}) and stayed for {} ms: detach it or stop the process holding it before starting commpass on that interface",
      holder == 0 ? std::string("unknown: it was gone by the time it was queried") : std::to_string(holder),
      if_indextoname(static_cast<unsigned>(ifindex), name.data()) != nullptr ? name.data() : "?", ifindex,
      BUSY_ATTEMPTS * BUSY_PAUSE.count());
}

namespace {
/**
 * One pass over the modes, best first: the probe program is opened, loaded, attached and detached in each.
 * \return the first mode the interface takes, NONE when it takes none, or nullopt when no mode attached and an
 * attempt met a program already attached (EBUSY/EEXIST). Its id lands in `busy_id`, 0 when it was gone again by the
 * time it was queried.
 * \throws `EnvironmentError` (`xdp-attach`) when the kernel answers EPERM to the load in SKB mode or to an attach.
 */
std::optional<system::XdpSupport> probe_once(int ifindex, unsigned &busy_id) {
  bool busy = false;
  for (const AttachMode mode : ATTACH_MODES_BEST_FIRST) {
    const std::unique_ptr<struct bpf_object, decltype(&bpf_object__close)> obj(
        bpf_object__open_mem(PROBE_ELF.data(), PROBE_ELF.size(), nullptr), bpf_object__close);
    if (!obj) {
      continue;
    }

    // The embedded ELF's one program.
    const std::unique_ptr<struct bpf_program, decltype(&bpf_program__unload)> prog(
        bpf_object__find_program_by_name(obj.get(), "xdp_main"), bpf_program__unload);
    if (!prog) {
      continue;
    }

    // A hardware-offloaded program is loaded for its device.
    if (mode == AttachMode::HW) {
      bpf_program__set_ifindex(prog.get(), ifindex);
    }
    int status = bpf_object__load(obj.get());
    if (status < 0) {
      if (mode == AttachMode::SKB && status == -EPERM) {
        throw EnvironmentError(ErrorCode::XDP_ATTACH,
                               "Permission denied while inserting XDP programs. Please run as root.");
      }
      continue;
    }

    status = bpf_xdp_attach(ifindex, bpf_program__fd(prog.get()), static_cast<std::uint32_t>(mode), nullptr);
    if (status < 0) {
      if (status == -EPERM) {
        throw EnvironmentError(ErrorCode::XDP_ATTACH, "Permission denied");
      }
      if (status == -EBUSY || status == -EEXIST) {
        busy = true;
        busy_id = 0;
        (void) bpf_xdp_query_id(ifindex, 0, &busy_id);
      }
      continue;
    }

    // The mode attached: it is the answer, and the probe program goes at once.
    bpf_xdp_detach(ifindex, static_cast<std::uint32_t>(mode), nullptr);
    return static_cast<system::XdpSupport>(mode);
  }

  if (busy) {
    return std::nullopt;
  }
  return system::XdpSupport::NONE;
}
}  // namespace

namespace {
/** What the process remembers per interface, under one lock: the probes' results and counts, and the mode its own
 * dispatcher holds. */
struct ProbeCache {
  std::mutex mutex;
  std::map<int, system::XdpSupport> results;
  std::map<int, std::size_t> attempts;

  /** The dispatchers this process holds, by interface (\see record_attached). */
  std::map<int, system::XdpSupport> attached;
};

ProbeCache &probe_cache() {
  static ProbeCache cache;
  return cache;
}

/** The mode this process's own dispatcher holds `ifindex` in, when it does (\see record_attached). */
std::optional<system::XdpSupport> attached_mode(int ifindex) {
  ProbeCache &cache = probe_cache();
  const std::scoped_lock lock(cache.mutex);
  const auto it = cache.attached.find(ifindex);
  return it == cache.attached.end() ? std::nullopt : std::optional<system::XdpSupport>(it->second);
}

/**
 * Probes with the busy retry (\see BUSY_ATTEMPTS).
 * \throws `EnvironmentError` (`xdp-attach`) when the interface stays busy for the whole window, with a message that
 *         names the holder, or as `probe_once` does.
 */
system::XdpSupport probe_now(int ifindex) {
  unsigned busy_id = 0;
  for (int attempt = 0; attempt < BUSY_ATTEMPTS; ++attempt) {
    if (const std::optional<system::XdpSupport> support = probe_once(ifindex, busy_id); support.has_value()) {
      return *support;
    }
    // Busy with this process's own dispatcher (another instance's, attached meanwhile): its mode is the result.
    if (const std::optional<system::XdpSupport> own = attached_mode(ifindex); own.has_value()) {
      return *own;
    }
    std::this_thread::sleep_for(BUSY_PAUSE);
  }
  throw EnvironmentError(ErrorCode::XDP_ATTACH, busy_interface_message(ifindex, busy_id));
}
}  // namespace

system::XdpSupport probe_support(int ifindex, bool fresh) {
  ProbeCache &cache = probe_cache();
  {
    const std::scoped_lock lock(cache.mutex);
    if (!fresh) {
      if (const auto it = cache.results.find(ifindex); it != cache.results.end()) {
        return it->second;
      }
    }
    ++cache.attempts[ifindex];
  }

  // Not under the lock: a probe sleeps through a transient busy (up to a second), and two instances' inits may probe
  // two interfaces at once.
  const system::XdpSupport support = probe_now(ifindex);
  const std::scoped_lock lock(cache.mutex);
  cache.results[ifindex] = support;
  return support;
}

void record_attached(int ifindex, system::XdpSupport mode) {
  ProbeCache &cache = probe_cache();
  const std::scoped_lock lock(cache.mutex);
  cache.attached[ifindex] = mode;
}

void forget_attached(int ifindex) {
  ProbeCache &cache = probe_cache();
  const std::scoped_lock lock(cache.mutex);
  cache.attached.erase(ifindex);
}

std::size_t probe_attempts(int ifindex) noexcept {
  ProbeCache &cache = probe_cache();
  const std::scoped_lock lock(cache.mutex);
  const auto it = cache.attempts.find(ifindex);
  return it == cache.attempts.end() ? 0 : it->second;
}

bool syscall_programs_supported() noexcept {
  // libbpf's probe loads a trivial program of the type and returns 1 (yes), 0 (the kernel refuses the type) or a
  // negative errno (the probe itself failed: read as no). Once per process: the kernel does not change.
  static const bool SUPPORTED = libbpf_probe_bpf_prog_type(BPF_PROG_TYPE_SYSCALL, nullptr) == 1;
  return SUPPORTED;
}

bool may_attach() noexcept {
  // The effective capability set, from /proc/self/status ("CapEff:\t<hex>"): a 64-bit mask with one bit per
  // capability, numbered as <linux/capability.h> numbers them (CAP_NET_ADMIN is bit 12, CAP_BPF bit 39).
  std::ifstream status("/proc/self/status");
  std::string line;
  while (std::getline(status, line)) {
    if (!line.starts_with("CapEff:")) {
      continue;
    }
    // The mask is written in hex.
    const std::uint64_t caps = std::strtoull(line.c_str() + sizeof("CapEff:") - 1, nullptr, 16);
    const auto has = [caps](unsigned capability) {
      return ((caps >> capability) & 1U) != 0;
    };
    return has(CAP_NET_ADMIN) && (has(CAP_BPF) || has(CAP_SYS_ADMIN));
  }
  return ::geteuid() == 0;  // the file could not be read: the privilege follows the user
}

std::span<const std::uint8_t> probe_program() noexcept {
  return PROBE_ELF;
}

}  // namespace commpass::xdp
