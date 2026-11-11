#pragma once

#include "utils/error.h"

#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <infiniband/verbs.h>
#include <memory>
#include <string>

/*
 * The device helpers (layer 7, backends/rdma): opening a device by the name the interface reported, and the port's
 * MTU as the verbs encode it (a code, not bytes). With the MTU comes the datagram payload it allows. The contexts
 * open the device through here; the pairs and the multicast channel read the MTU.
 */

namespace commpass::backends::rdma {

/**
 * Open the RDMA device named `device_name`.
 * \param device_name The device's name, as the interface reported it.
 * \return The opened device context. The caller owns it, and the device closes when the pointer dies.
 * \throws `EnvironmentError` (`verbs-setup`) when the device list cannot be read, no device has the name, or the
 *         device refuses to open.
 */
inline std::unique_ptr<struct ibv_context, decltype(&ibv_close_device)> open_device(const std::string &device_name) {
  // The list is owned for the whole function: a refusal below frees it too.
  const std::unique_ptr<struct ibv_device *, decltype(&ibv_free_device_list)> devices(ibv_get_device_list(nullptr),
                                                                                      ibv_free_device_list);
  if (devices == nullptr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to get device list");
  }

  struct ibv_device *device = nullptr;
  for (int i = 0; devices.get()[i] != nullptr; i++) {
    if (device_name == devices.get()[i]->name) {
      device = devices.get()[i];
      break;
    }
  }

  if (device == nullptr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, fmt::format("RDMA device {} not found", device_name));
  }

  struct ibv_context *context = ibv_open_device(device);
  if (context == nullptr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, fmt::format("RDMA device {} could not be opened", device_name));
  }
  return {context, ibv_close_device};
}

/** The byte size an ibv_mtu names (IBV_MTU_256 = 1 to IBV_MTU_4096 = 5). */
[[nodiscard]] constexpr std::size_t mtu_bytes(ibv_mtu mtu) noexcept {
  return std::size_t{256} << (static_cast<unsigned>(mtu) - 1);
}

/** The Global Route Header every UD datagram carries in front of the payload. */
inline constexpr std::size_t GRH_BYTES = 40;

/** The largest UD payload on a port with that active MTU: its bytes less the GRH. */
[[nodiscard]] constexpr std::size_t ud_payload_limit(ibv_mtu active) noexcept {
  return mtu_bytes(active) - GRH_BYTES;
}

/** `raw` as an ibv_mtu when it names one (IBV_MTU_256 to IBV_MTU_4096), else `fallback`: a port that is down reports 0,
 * and mtu_bytes would shift by -1. */
[[nodiscard]] constexpr ibv_mtu checked_mtu(int raw, ibv_mtu fallback) noexcept {
  return raw >= IBV_MTU_256 && raw <= IBV_MTU_4096 ? static_cast<ibv_mtu>(raw) : fallback;
}

/**
 * The port's active MTU: the ceiling of a UD datagram and of `path_mtu` for a queue pair on the port, since the kernel
 * rejects RTR with EINVAL above it. On a multi-port VPI card the two ports may differ (IB 4096, RoCE 1024).
 * \param context the device, or nullptr
 * \param port the port number
 * \param fallback what to return when the query fails: 1024 is the safe lower bound every port serves
 */
[[nodiscard]] ibv_mtu active_mtu(struct ibv_context *context, std::uint8_t port,
                                 ibv_mtu fallback = IBV_MTU_1024) noexcept;

}  // namespace commpass::backends::rdma
