#pragma once

#include "backends/offload.h"
#include "system/cluster.h"
#include "xdp/programs/dispatcher.h"

#include <functional>
#include <memory>

/*
 * The XDP implementation of the offload seam (layer 7, backends, over the layer-6 dispatcher). A routine's
 * description is generated into a sub-program, compiled through the store and attached into a slot of the
 * interface's shared dispatcher; removal is by slot and generation. The UDP and AF_XDP backends lend one from
 * `Backend::offload()`, the facade holds one on a single node (`make_xdp_offload`, declared with the registry);
 * RDMA has none by design.
 */

namespace commpass::backends {

/**
 * The offload over the interface's XDP dispatcher. The dispatcher is attached on the first `install`: the function
 * the facade hands over probes and attaches lazily, so a program that registers no kernel-side routine never
 * probes. `names` and `remove` never attach.
 */
class XdpOffload final : public Offload {
 public:
  /**
   * Keep the function that gives the dispatcher, and the cluster. Nothing is attached here: the first routine
   * installed calls the function.
   * \param dispatcher the interface's dispatcher, attached on the first call (`Commpass::xdp_dispatcher`).
   * \param cluster the instance's cluster: the routines gate on its members and its own position.
   */
  XdpOffload(std::function<xdp::Dispatcher &()> dispatcher, system::Cluster &cluster)
      : m_dispatcher(std::move(dispatcher)), m_cluster(cluster) {}

  /** Always true: the XDP offload takes every routine. A constraint of an attach mode would be checked here. */
  [[nodiscard]] bool accepts(const RoutineSpec &spec) const noexcept override;

  /** Generate, compile and attach the RECEIVE or TIMEOUT sub-program. A TIMEOUT is armed from registration where the
   * kernel runs syscall programs, else by its first packet, which the registration logs once. */
  OffloadHandle install(const RoutineSpec &spec) override;

  /** Generate, compile and attach the QUORUM sub-program; the handle names its slot and the slot's generation. */
  xdp::QuorumHandle install_quorum(const RoutineSpec &spec) override;

  /** Detach the routine the handle names. \throws `LogicError` (`stale-offload-handle`) when the handle's generation
   * is not the slot's. */
  void remove(const OffloadHandle &handle) override;
  [[nodiscard]] bool names(const OffloadHandle &handle) const noexcept override;

 private:
  std::function<xdp::Dispatcher &()> m_dispatcher;
  system::Cluster &m_cluster;

  /** The dispatcher once attached, so `names` and `remove` need not call the function (which would attach). */
  xdp::Dispatcher *m_attached{nullptr};

  /** The dispatcher, attached on the first call. */
  xdp::Dispatcher &dispatcher();
};

}  // namespace commpass::backends
