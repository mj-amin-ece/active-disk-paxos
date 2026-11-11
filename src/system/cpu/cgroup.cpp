#include "system/cpu/cgroup.h"

#include "utils/error.h"

/*
 * The cgroup wrapper's calls into libcgroup (layer 3, system): open or create, attach, the verified core write, the
 * restore.
 */

namespace commpass::system {

CGroupInitializer::CGroupInitializer() {
  if (cgroup_init() != 0) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE, "Failed to initialize libcgroup");
  }
}

void CGroup::CGroupFree::operator()(struct cgroup *cgroup) const noexcept {
  cgroup_free(&cgroup);
}

CGroup::CGroup(struct cgroup *group, Origin origin, std::string name)
    : m_created(origin == Origin::CREATED), m_cgroup(group), m_name(std::move(name)) {
  if (m_cgroup == nullptr) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE, "Failed to create cgroup");
  }
  if (origin == Origin::OPENED && cgroup_get_cgroup(m_cgroup.get()) != 0) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE, "Failed to get cgroup");
  }
  m_controller = cgroup_get_controller(m_cgroup.get(), "cpuset");
  if (m_controller == nullptr) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE, "Failed to get cpuset controller");
  }

  char *text = nullptr;
  if (cgroup_get_value_string(m_controller, "cpuset.cpus", &text) == 0 && text != nullptr) {
    m_initial_state = std::string(text);
    free(text);
  }
  // An empty list means "the parent's set": the kernel refuses an empty list on a populated cgroup and libcgroup
  // writes nothing for one. So the state to restore is the effective set read now; otherwise user.slice would stay
  // narrowed after every isolated run.
  if (m_initial_state.empty() && origin == Origin::OPENED) {
    m_initial_state = effective_cpus();
  }
}

CGroup::CGroup(const std::string &name) : CGroup(cgroup_new_cgroup(name.c_str()), Origin::OPENED, name) {}

CGroup CGroup::create(const std::string &name) {
  auto *cgroup = cgroup_new_cgroup(name.c_str());
  auto *controller = cgroup_add_controller(cgroup, "cpuset");
  if (controller == nullptr) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE, "Failed to add cpuset controller");
  }
  cgroup_add_value_string(controller, "cpuset.cpus", "");
  const int status = cgroup_create_cgroup(cgroup, 0);
  if (status != 0) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE,
                           fmt::format("Failed to create cgroup {}: {}", name, cgroup_strerror(status)));
  }
  return CGroup(cgroup, Origin::CREATED, name);
}

CGroup::~CGroup() {
  if (!m_cgroup) {
    return;
  }

  // Best effort on the way out, but not silent: a restore that fails, or that the kernel did not take, leaves the
  // node's cpuset as the run left it. A created cgroup with an empty list is deleted as is.
  if (!m_initial_state.empty()) {
    if (const int status = cgroup_set_value_string(m_controller, "cpuset.cpus", m_initial_state.c_str()); status != 0) {
      Logger::get().warning("cgroup {}: restoring cpuset.cpus = {} failed: {}", m_name, m_initial_state,
                            cgroup_strerror(status));
    } else if (const int mod = cgroup_modify_cgroup(m_cgroup.get()); mod != 0) {
      Logger::get().warning("cgroup {}: restoring cpuset.cpus = {} failed: {}", m_name, m_initial_state,
                            cgroup_strerror(mod));
    } else if (!m_created) {
      try {
        if (const std::string effective = effective_cpus(); effective != m_initial_state) {
          Logger::get().warning("cgroup {}: restoring cpuset.cpus = {} was accepted but cpuset.cpus.effective is '{}'",
                                m_name, m_initial_state, effective);
        }
      } catch (const std::exception &e) {  // a destructor says what it can
        Logger::get().warning("cgroup {}: the restore of cpuset.cpus = {} could not be verified: {}", m_name,
                              m_initial_state, e.what());
      }
    }
  }

  if (m_created) {
    if (const int status = cgroup_delete_cgroup(m_cgroup.get(), 0); status != 0) {
      Logger::get().warning("cgroup {}: delete failed: {}", m_name, cgroup_strerror(status));
    }
  }
}

void CGroup::attach() const {
  if (cgroup_attach_task(m_cgroup.get()) != 0) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE, "Failed to attach task to cgroup");
  }
}

void CGroup::reset_cores(std::size_t max_cores) {
  m_initial_state = fmt::format("{}-{}", 0, max_cores - 1);
  write_cpus(m_initial_state);
}

void CGroup::write_cpus(const std::string &interval) const {
  if (const int status = cgroup_set_value_string(m_controller, "cpuset.cpus", interval.c_str()); status != 0) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE,
                           fmt::format("cgroup {}: cpuset.cpus = {}: {}", m_name, interval, cgroup_strerror(status)));
  }
  if (const int status = cgroup_modify_cgroup(m_cgroup.get()); status != 0) {
    throw EnvironmentError(
        ErrorCode::CGROUP_WRITE,
        fmt::format("cgroup {}: cpuset.cpus = {}: modify failed: {}", m_name, interval, cgroup_strerror(status)));
  }
  const std::string effective = effective_cpus();
  if (effective != interval) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE,
                           fmt::format("cgroup {}: cpuset.cpus = {} was accepted but cpuset.cpus.effective is '{}'",
                                       m_name, interval, effective));
  }
}

std::string CGroup::effective_cpus() const {
  // Re-read from the kernel: the struct caches what was last set, not what took effect.
  const std::unique_ptr<struct cgroup, CGroupFree> fresh(cgroup_new_cgroup(m_name.c_str()));
  if (!fresh || cgroup_get_cgroup(fresh.get()) != 0) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE, fmt::format("cgroup {}: cannot re-read the cgroup", m_name));
  }
  auto *controller = cgroup_get_controller(fresh.get(), "cpuset");
  char *text = nullptr;
  if (controller == nullptr || cgroup_get_value_string(controller, "cpuset.cpus.effective", &text) != 0
      || text == nullptr) {
    throw EnvironmentError(ErrorCode::CGROUP_WRITE,
                           fmt::format("cgroup {}: cannot read cpuset.cpus.effective", m_name));
  }

  std::string value(text);
  free(text);
  while (!value.empty() && (value.back() == '\n' || value.back() == ' ')) {
    value.pop_back();
  }
  return value;
}
}  // namespace commpass::system
