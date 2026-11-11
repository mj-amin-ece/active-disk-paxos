#pragma once
// A sysfs tree of a made-up host under a temporary directory, for the unit tests of the topology reader. It has:
// - `cpus` CPUs with `threads_per_core` SMT threads each (the sibling of CPU i is i + cpus/2 when 2),
// - `nodes` NUMA nodes holding equal shares of the physical cores with their siblings,
// - the data NIC `interface` on node `nic_node` (-1: no node file, as a virtual NIC),
// - the boot-isolated CPUs.
// Removed with the object.
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace test_support {

struct FakeSysfs {
  std::filesystem::path root;

  /** `online` names the online CPUs as the kernel's list does ("0-1,3": a gap is a hot-unplugged CPU); empty: every
   * CPU. */
  FakeSysfs(unsigned cpus, unsigned threads_per_core, unsigned nodes, int nic_node,
            const std::vector<unsigned> &isolated, const std::string &interface, const std::string &online = "")
      : root(std::filesystem::temp_directory_path()
             / ("commpass-fake-sysfs-" + std::to_string(getpid()) + "-" + std::to_string(++s_serial))) {
    const auto cpu_directory = root / "devices" / "system" / "cpu";
    std::filesystem::create_directories(cpu_directory);
    write(cpu_directory / "online", online.empty() ? "0-" + std::to_string(cpus - 1) : online);
    write(cpu_directory / "isolated", join(isolated));

    // Each CPU gets its topology directory and the list of its core's threads.
    const unsigned physical = cpus / threads_per_core;
    for (unsigned cpu = 0; cpu < cpus; ++cpu) {
      std::filesystem::create_directories(cpu_directory / ("cpu" + std::to_string(cpu)) / "topology");
      std::vector<unsigned> siblings{cpu % physical};
      if (threads_per_core == 2) {
        siblings.push_back((cpu % physical) + physical);
      }
      write(cpu_directory / ("cpu" + std::to_string(cpu)) / "topology" / "thread_siblings_list", join(siblings));
    }

    // Each node lists its share of the cores, with their siblings.
    const unsigned per_node = physical / nodes;
    for (unsigned node = 0; node < nodes; ++node) {
      std::vector<unsigned> list;
      for (unsigned core = node * per_node; core < (node + 1) * per_node; ++core) {
        list.push_back(core);
        if (threads_per_core == 2) {
          list.push_back(core + physical);
        }
      }
      const auto node_directory = root / "devices" / "system" / "node" / ("node" + std::to_string(node));
      std::filesystem::create_directories(node_directory);
      write(node_directory / "cpulist", join(list));
    }

    // The NIC's device directory, with its node file unless the NIC has no node.
    const auto device = root / "class" / "net" / interface / "device";
    std::filesystem::create_directories(device);
    if (nic_node >= 0) {
      write(device / "numa_node", std::to_string(nic_node));
    }
  }

  ~FakeSysfs() { std::filesystem::remove_all(root); }

  /** Overwrite the NIC's node file with `text` (a malformed file, for the reader's guard). */
  void nic_node_text(const std::string &interface, const std::string &text) const {
    write(root / "class" / "net" / interface / "device" / "numa_node", text);
  }

  FakeSysfs(const FakeSysfs &) = delete;
  FakeSysfs &operator=(const FakeSysfs &) = delete;

 private:
  static inline int s_serial{0};

  static void write(const std::filesystem::path &path, const std::string &text) {
    std::ofstream out(path);
    out << text << '\n';
  }

  static std::string join(const std::vector<unsigned> &cpus) {
    std::string out;
    for (const unsigned cpu : cpus) {
      out += (out.empty() ? "" : ",") + std::to_string(cpu);
    }
    return out;
  }
};

}  // namespace test_support
