#include "mem/state_memory.h"

#include "utils/error.h"

#include <cstring>
#include <fmt/format.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

/*
 * The state memory's mappings (layer 1, mem): the anonymous pages at creation, the BPF map's pages mapped over the
 * same address at the offload, the unmap at the end.
 */

namespace commpass::mem {

namespace {
/** `bytes` rounded up to whole pages, at least one: what mmap maps. */
std::size_t page_rounded(std::size_t bytes) {
  const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  const std::size_t pages = (bytes + page - 1) / page;
  return (pages == 0 ? 1 : pages) * page;
}
}  // namespace

StateMemory::StateMemory(std::size_t object_size)
    : m_object_size(object_size), m_mapped_size(page_rounded(object_size)) {
  void *memory = ::mmap(nullptr, m_mapped_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (memory == MAP_FAILED) {
    throw EnvironmentError(
        ErrorCode::ALLOCATION,
        fmt::format("Failed to map state memory ({} bytes): {}", m_mapped_size, std::strerror(errno)));
  }
  m_address = memory;
}

StateMemory::~StateMemory() {
  if (m_destroy != nullptr) {
    m_destroy(m_address);
  }
  if (m_address != nullptr) {
    (void) ::munmap(m_address, m_mapped_size);
  }
}

void StateMemory::remap_onto(int fd) {
  // The bytes the user wrote before the offload are what the kernel must read: out of the private pages, then back
  // into the map's.
  std::vector<unsigned char> bytes(m_object_size);
  std::memcpy(bytes.data(), m_address, m_object_size);
  const void *memory = ::mmap(m_address, m_mapped_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
  if (memory == MAP_FAILED) {
    // A MAP_FIXED that fails leaves the existing mapping in place: the kernel replaces pages only on success.
    throw EnvironmentError(
        ErrorCode::XDP_SETUP,
        fmt::format("Failed to map the state's BPF map over the state memory: {}", std::strerror(errno)));
  }
  std::memcpy(m_address, bytes.data(), m_object_size);
  m_shared = true;
}

}  // namespace commpass::mem
