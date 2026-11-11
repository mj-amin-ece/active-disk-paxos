#include "xdp/programs/dispatcher.h"

#include "utils/error.h"
#include "xdp/attach_mode.h"
#include "xdp/dispatcher_elf.inc"  // DISPATCHER_ELF: src/xdp/dispatcher.c compiled at build time

#include <bpf/bpf.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unistd.h>

/*
 * The dispatcher (layer 6, xdp). It loads its embedded object and attaches it to the interface by a link. It gives
 * out and takes back the program slots, and reads and writes the used word. One dispatcher per interface is shared
 * through a process-wide table.
 */

namespace commpass::xdp {
std::span<const std::uint8_t> Dispatcher::embedded_object() noexcept {
  return DISPATCHER_ELF;
}

std::uint32_t Dispatcher::used_word() const {
  const std::scoped_lock lock(m_mutex);
  const std::uint32_t key = 0;
  std::uint32_t word = 0;
  if (const int status = bpf_map__lookup_elem(m_used, &key, sizeof key, &word, sizeof word, 0); status < 0) {
    throw EnvironmentError(ErrorCode::XDP_SETUP,
                           fmt::format("dispatcher: the used word cannot be read: {}", strerror(-status)));
  }
  return word;
}

void Dispatcher::set_used_bit(std::size_t slot, bool used) {
  const std::scoped_lock lock(m_mutex);
  const std::uint32_t bit = 1U << slot;
  const std::uint32_t word = used ? (used_word() | bit) : (used_word() & ~bit);
  const std::uint32_t key = 0;
  if (const int status = bpf_map__update_elem(m_used, &key, sizeof key, &word, sizeof word, BPF_ANY); status < 0) {
    throw EnvironmentError(
        ErrorCode::XDP_SETUP,
        fmt::format("dispatcher: the used word cannot be written for slot {}: {}", slot, strerror(-status)));
  }
}

std::size_t Dispatcher::acquire_program_slot(bool front) {
  const std::scoped_lock lock(m_mutex);
  if (m_replaced_programs.all()) {
    throw ConfigError(ErrorCode::CAPACITY, "No more program slots available");
  }

  std::size_t slot = m_replaced_programs.size();
  if (front) {
    for (int i = 0; i < MAX_PROGRAMS; i++) {
      if (!m_replaced_programs.test(i)) {
        slot = i;
        break;
      }
    }
  } else {
    for (int i = MAX_PROGRAMS - 1; i >= 0; i--) {
      if (!m_replaced_programs.test(i)) {
        slot = i;
        break;
      }
    }
  }

  if (slot == m_replaced_programs.size()) {
    throw ConfigError(ErrorCode::CAPACITY, "No more program slots available");
  }

  m_replaced_programs.set(slot);
  return slot;
}

void Dispatcher::release_program_slot(std::size_t slot) {
  const std::scoped_lock lock(m_mutex);
  if (slot >= MAX_PROGRAMS) {
    throw LogicError(ErrorCode::SLOT_STATE, "Invalid program slot index");
  }
  if (!m_replaced_programs.test(slot)) {
    throw LogicError(ErrorCode::SLOT_STATE, "Program slot is not in use or was already released");
  }

  m_replaced_programs.reset(slot);
}

SubProgram &Dispatcher::program_in_slot(std::size_t slot) {
  const std::scoped_lock lock(m_mutex);
  if (slot >= MAX_PROGRAMS || m_subprograms[slot] == nullptr) {
    throw LogicError(ErrorCode::SLOT_STATE, fmt::format("dispatcher: slot {} holds no kernel-side routine", slot));
  }
  return *m_subprograms[slot];
}

void Dispatcher::remove(std::size_t slot) {
  const std::scoped_lock lock(m_mutex);
  (void) program_in_slot(slot);  // throws when the slot holds no routine
  set_used_bit(slot, false);     // before the link goes: no packet calls into the slot while it is detached
  m_subprograms[slot].reset();   // the link's destructor detaches the program
  release_program_slot(slot);
  ++m_generations[slot];
}

bool Dispatcher::holds(std::size_t slot, std::uint64_t generation) const noexcept {
  const std::scoped_lock lock(m_mutex);
  return slot < MAX_PROGRAMS && m_subprograms[slot] != nullptr && m_generations[slot] == generation;
}

std::uint64_t Dispatcher::generation_of(std::size_t slot) const {
  const std::scoped_lock lock(m_mutex);
  if (slot >= MAX_PROGRAMS) {
    throw LogicError(ErrorCode::SLOT_STATE, fmt::format("dispatcher: no slot {}", slot));
  }
  return m_generations[slot];
}

Dispatcher::~Dispatcher() {
  if (m_link_fd >= 0) {
    forget_attached(m_ifindex);  // before the link goes: a probe then meets a free interface, or another holder
    close(m_link_fd);            // the kernel detaches the program with the link
  }
}

Dispatcher::Dispatcher(Dispatcher &&other) noexcept
    : Program(std::move(other)), m_replaced_programs(other.m_replaced_programs), m_used(other.m_used),
      m_ifindex(other.m_ifindex), m_mode(other.m_mode), m_link_fd(other.m_link_fd),
      m_afxdp_progs(std::move(other.m_afxdp_progs)), m_subprograms(std::move(other.m_subprograms)),
      m_generations(other.m_generations) {
  other.m_link_fd = -1;  // one owner of the link
}

Dispatcher::Dispatcher(int ifindex, system::XdpSupport xdp_support)
    : Program(embedded_object(), "dispatcher"), m_ifindex(ifindex), m_mode(xdp_support) {
  if (m_mode == system::XdpSupport::NONE) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "Interface does not support XDP");
  }

  if (bpf_object__load(m_object.get()) < 0) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "Failed to load BPF dispatcher object");
  }

  // The data section holding the used word (libbpf names an internal map by its section): the chain's one read per
  // packet.
  m_used = bpf_object__find_map_by_name(m_object.get(), ".bss");
  if (m_used == nullptr) {
    throw EnvironmentError(ErrorCode::XDP_SETUP,
                           "dispatcher: the embedded object has no data section for the used word");
  }

  // A link, not a legacy attach: the program goes with the last descriptor that holds it. A process that dies
  // therefore does not leave it on the NIC for the next one to trip over.
  bpf_link_create_opts opts{};
  opts.sz = sizeof(opts);
  opts.flags = static_cast<std::uint32_t>(m_mode);

  // The interface may be held for a moment: by a probe of this process on another thread, or by one of another
  // process. Two instances registering at once meet this: the embedded program attaches in a millisecond, inside
  // the other probe's window. So the attach waits a holder out over the probe's own window before it throws.
  for (int attempt = 0;; ++attempt) {
    m_link_fd = bpf_link_create(program_fd(), m_ifindex, BPF_XDP, &opts);
    const bool busy = m_link_fd < 0 && (-m_link_fd == EBUSY || -m_link_fd == EEXIST);
    if (!busy || attempt + 1 >= BUSY_ATTEMPTS) {
      break;
    }
    std::this_thread::sleep_for(BUSY_PAUSE);
  }

  if (m_link_fd < 0) {
    if (-m_link_fd == EBUSY || -m_link_fd == EEXIST) {
      // The holder named is the one still there after the window, not a probe that left during it.
      unsigned holder = 0;
      (void) bpf_xdp_query_id(m_ifindex, 0, &holder);
      throw EnvironmentError(ErrorCode::XDP_ATTACH, busy_interface_message(m_ifindex, holder));
    }
    throw EnvironmentError(ErrorCode::XDP_ATTACH,
                           fmt::format("Failed to attach the XDP program to ifindex {} in mode {}: {}", m_ifindex,
                                       static_cast<std::uint32_t>(m_mode), strerror(-m_link_fd)));
  }

  record_attached(m_ifindex, m_mode);  // a probe of another instance meeting this link returns this mode
}

namespace {
// The process-wide table of the dispatchers, one per interface, and its lock: function-local statics, so the
// deleter below reaches them in any order of static destruction.
std::mutex &table_mutex() {
  static std::mutex mutex;
  return mutex;
}

std::map<int, std::weak_ptr<Dispatcher>> &table() {
  static std::map<int, std::weak_ptr<Dispatcher>> entries;
  return entries;
}
}  // namespace

std::shared_ptr<Dispatcher> Dispatcher::shared(int ifindex, system::XdpSupport xdp_support) {
  for (;;) {
    // Held through the attach: a second instance finds the first's entry, never a second program.
    std::unique_lock<std::mutex> lock(table_mutex());
    if (const auto it = table().find(ifindex); it != table().end()) {
      if (std::shared_ptr<Dispatcher> live = it->second.lock()) {
        return live;
      }
      // Expired but still listed: the last owner's deleter is on its way to this lock, where it erases the entry
      // and closes the link. A fresh attach now would meet the old link (EBUSY): let the deleter finish.
      lock.unlock();
      std::this_thread::yield();
      continue;
    }

    // The deleter erases the entry and detaches under the table's lock. The next owner therefore either shares the
    // live dispatcher or attaches after the old link is closed, and never meets it.
    auto fresh = std::shared_ptr<Dispatcher>(new Dispatcher(ifindex, xdp_support), [](Dispatcher *gone) {
      const std::scoped_lock table_lock(table_mutex());
      if (const auto it = table().find(gone->m_ifindex); it != table().end() && it->second.expired()) {
        table().erase(it);
      }
      delete gone;  // closes the link: the kernel detaches the program
    });
    table()[ifindex] = fresh;
    return fresh;
  }
}

SocketRedirect &Dispatcher::get_afxdp_program(std::uint16_t port) {
  const std::scoped_lock lock(m_mutex);
  return m_afxdp_progs.at(port);
}
}  // namespace commpass::xdp
