#pragma once

#include "utils/error.h"
#include "utils/intervals.h"
#include "utils/logger.h"

#include <cstdint>
#include <fmt/format.h>
#include <libcgroup.h>
#include <memory>
#include <string>

/*
 * A cpuset cgroup as a resource (layer 3, system): opened or created through libcgroup, its core set written and
 * verified, its original set restored when the object dies. The CPU model holds one for commpass and one per
 * cgroup it moves off the isolated cores.
 */

namespace commpass::system {

/** libcgroup's one-time initialisation, as an object the CPU model holds first. */
struct CGroupInitializer {
  /** `cgroup_init`. \throws `EnvironmentError` (`cgroup-write`) when libcgroup cannot initialise (no cgroup mount). */
  CGroupInitializer();
};

// CGroupInitializer holds no state: it exists for the call its constructor makes.
static_assert(sizeof(CGroupInitializer) == 1);

/**
 * A cpuset cgroup through libcgroup, restored on destruction: the core set it had when opened is written back,
 * and a cgroup this object created is deleted.
 */
class CGroup {
 private:
  /** The deleter of libcgroup's handle. */
  struct CGroupFree {
    /** Frees libcgroup's structure with `cgroup_free`: the handle in memory, not the cgroup in the kernel. */
    void operator()(struct cgroup *cgroup) const noexcept;
  };

  /** Where the cgroup came from: created by this object (commpass's own) or opened (a cgroup isolated away). */
  enum class Origin : std::uint8_t { OPENED, CREATED };

  /** Whether this object created the cgroup, and so deletes it. */
  bool m_created{false};
  std::unique_ptr<struct cgroup, CGroupFree> m_cgroup;

  /** The cpuset controller of the cgroup. */
  struct cgroup_controller *m_controller;

  /**
   * The cores the cgroup had when opened (`cpuset.cpus`), written back and verified by the destructor. When that
   * list was empty, its effective set instead: the kernel refuses an empty list on a populated cgroup.
   */
  std::string m_initial_state;

  /** The cgroup's name, to re-read it from the kernel (\see effective_cpus). */
  std::string m_name;

  /** Wraps libcgroup's handle `group` of the cgroup `name`; `origin` says whether this object made it. */
  CGroup(struct cgroup *group, Origin origin, std::string name);

  /**
   * Write `cpuset.cpus` and verify the kernel took it.
   * \throws `EnvironmentError` (`cgroup-write`) when libcgroup refuses the write or when `cpuset.cpus.effective` does
   *         not read back the request (a core outside the parent's set, a controller that is not enabled).
   */
  void write_cpus(const std::string &interval) const;

 public:
  /**
   * The existing cgroup `name`, opened (not created).
   * \throws `EnvironmentError` (`cgroup-write`) when it cannot be read or has no cpuset controller.
   */
  explicit CGroup(const std::string &name);

  CGroup(CGroup &&other) = default;

  /**
   * Create a new cgroup `name` in the kernel, with a cpuset controller and no cores; the destructor deletes it.
   * \throws `EnvironmentError` (`cgroup-write`) when the kernel refuses (no root, no cgroup v2).
   */
  static CGroup create(const std::string &name);

  /** Restores the cores the cgroup had (a WARNING when that fails) and deletes a cgroup this object created. */
  ~CGroup();

  /** Move the calling process into the cgroup. \throws `EnvironmentError` (`cgroup-write`) when libcgroup refuses. */
  void attach() const;

  /**
   * Assign `cores` to the cgroup and verify the kernel took them. Without the verification an isolation that did
   * not happen would look identical to one that did.
   * \throws `EnvironmentError` (`cgroup-write`) when the write is refused or does not take effect.
   */
  void assign_cores(const std::ranges::range auto &cores) const { write_cpus(utils::interval_to_string(cores)); }

  /** The content of `cpuset.cpus.effective`, what the kernel actually granted. */
  [[nodiscard]] std::string effective_cpus() const;

  /**
   * Give the cgroup every core up to `max_cores` and make that its state to restore.
   * \throws `EnvironmentError` (`cgroup-write`) when the write is refused or does not take effect.
   */
  void reset_cores(std::size_t max_cores);
};

}  // namespace commpass::system
