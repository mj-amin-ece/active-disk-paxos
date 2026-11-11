#pragma once

#include "system/nic/xdp_support.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <linux/if_link.h>
#include <span>
#include <string>

/*
 * The XDP attach modes and the support probe (layer 6, xdp): which mode an interface takes, and whether this
 * process may attach at all. The mode is found by attaching a trivial program in each mode, best first, once per
 * interface per process. The facade probes before deciding on AF_XDP or a kernel-side routine; the record carries
 * the result.
 */

namespace commpass::xdp {

/** The modes an XDP program can be attached in (the kernel's XDP_FLAGS_*_MODE bits). */
enum class AttachMode : std::uint32_t {
  SKB = XDP_FLAGS_SKB_MODE,
  DRV = XDP_FLAGS_DRV_MODE,
  HW = XDP_FLAGS_HW_MODE,
};

/** The order the probe tries them in: the best first. */
inline constexpr std::array<AttachMode, 3> ATTACH_MODES_BEST_FIRST{AttachMode::HW, AttachMode::DRV, AttachMode::SKB};

// The record carries system::XdpSupport; its values are these flags.
static_assert(static_cast<std::uint32_t>(system::XdpSupport::SKB) == XDP_FLAGS_SKB_MODE);
static_assert(static_cast<std::uint32_t>(system::XdpSupport::DRV) == XDP_FLAGS_DRV_MODE);
static_assert(static_cast<std::uint32_t>(system::XdpSupport::HW) == XDP_FLAGS_HW_MODE);

/**
 * The XDP support of an interface: the best attach mode (HW, DRV, SKB) a trivial program attaches in, found by
 * attaching and detaching it. One probe per interface per process: the result is cached and every later call
 * returns it. `fresh` probes again and refreshes the cache (a test that holds a program on the interface asks for
 * it). A failure is not cached. Needs the privilege to attach (root, or CAP_NET_ADMIN with CAP_BPF or CAP_SYS_ADMIN):
 * \see may_attach.
 * \throws `EnvironmentError` (`xdp-attach`) when the process lacks the privilege, or another program holds the
 * interface for the whole window. Without the privilege the message is `Permission denied while inserting XDP
 * programs. Please run as root.` when the load is refused, and `Permission denied` when the attach is. A holder is
 * named: `an XDP program (id ...) is already attached to ... and stayed for ... ms: detach it ...`. A busy interface
 * is never read as no support.
 */
[[nodiscard]] system::XdpSupport probe_support(int ifindex, bool fresh = false);

/**
 * The window a transient holder of an interface is waited out over, by the probe and by the dispatcher's attach:
 * 40 attempts, 25 ms apart. A probe of another instance or process holds its program for microseconds; the embedded
 * dispatcher attaches in a millisecond, inside another thread's probe.
 */
inline constexpr int BUSY_ATTEMPTS = 40;
inline constexpr std::chrono::milliseconds BUSY_PAUSE{25};

/**
 * The refusal of an interface a program held for the whole window (\see BUSY_ATTEMPTS). The sentence names the
 * program's id (`holder`, 0 when it was gone by the time it was queried), the interface and the window. The probe
 * and the dispatcher's attach share it.
 */
[[nodiscard]] std::string busy_interface_message(int ifindex, unsigned holder);

/**
 * Tells the probe that this process holds `ifindex` in `mode`. A probe that meets the interface busy then returns
 * `mode` at once instead of waiting the window out against a program of this process. That is a second instance
 * probing after the first attached. `Dispatcher` calls it after its link is attached and `forget_attached` before the
 * link goes.
 */
void record_attached(int ifindex, system::XdpSupport mode);

/** \see record_attached */
void forget_attached(int ifindex);

/** How many times `probe_support` really probed `ifindex` in this process (the cache's seam for the tests). */
[[nodiscard]] std::size_t probe_attempts(int ifindex) noexcept;

/**
 * Whether this process may attach an XDP program: CAP_NET_ADMIN and (CAP_BPF or CAP_SYS_ADMIN) in its effective set
 * (`/proc/self/status`), which root has. The facade asks before probing on a node whose backend is automatic: a user
 * without the privilege runs over UDP or RDMA instead of failing at init.
 */
[[nodiscard]] bool may_attach() noexcept;

/**
 * Whether this kernel loads `SEC("syscall")` programs (`BPF_PROG_TYPE_SYSCALL`, Linux 5.14): what arms the timer of a
 * `timeout_kernel` at registration. Probed once per process through libbpf. A refused probe keeps the first matching
 * packet as the timer's arming, with a WARNING at registration. The timer map is 5.15's, so a kernel that loads the
 * program has syscall programs: the fallback covers the probe's refusal.
 */
[[nodiscard]] bool syscall_programs_supported() noexcept;

/** The probe program's ELF bytes, compiled from `src/xdp/probe.c` at build time (its entry is `xdp_main`). */
[[nodiscard]] std::span<const std::uint8_t> probe_program() noexcept;

}  // namespace commpass::xdp
