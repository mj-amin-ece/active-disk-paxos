#pragma once

#include "system/kernel.h"

#include <fmt/format.h>
#include <optional>
#include <string>
#include <string_view>

/*
 * The AF_XDP kernel rule (layer 7, backends): the mlx5 driver's fill-ring bug and the kernel that fixes it. The
 * backend's constructor runs the check and logs the result: a warning, never a refusal. The virtio and veth drivers
 * are not concerned.
 */

namespace commpass::backends::afxdp {

/** The first kernel with the mlx5 AF_XDP RX fix; `ansible/commpass/prepare.yaml` installs it. */
inline const system::KernelVersion MLX5_AFXDP_MIN_KERNEL{6, 17};

/**
 * The AF_XDP kernel rule as a check: on the mlx5 driver a kernel before 6.17 panics in mlx5e_post_rx_wqes when the
 * fill ring runs dry. A warning, not a refusal: the rule names a driver bug, not the backend. The virtio and veth
 * drivers run AF_XDP on 6.8.
 * \param driver the interface's driver name (`NetworkInterface::driver()`, empty when unknown)
 * \param running the kernel this process runs on
 * \return the warning to log, or nothing
 */
[[nodiscard]] inline std::optional<std::string> afxdp_kernel_warning(std::string_view driver,
                                                                     const system::KernelVersion &running) {
  if (driver == "mlx5_core" && running < MLX5_AFXDP_MIN_KERNEL) {
    return fmt::format(
        "AF_XDP on {} with kernel {}: kernels before {} panic in mlx5e_post_rx_wqes when the fill ring runs dry; ansible/commpass/prepare.yaml installs the HWE kernel",
        driver, running.to_string(), MLX5_AFXDP_MIN_KERNEL.to_string());
  }
  return std::nullopt;
}

}  // namespace commpass::backends::afxdp
