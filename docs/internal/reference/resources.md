# Further reading

!!! info "Source of truth"
    A reading list kept by hand. Nothing in the tree generates it. The
    docs-path check covers the in-tree paths it names and nothing else.

External material on the techniques commpass builds on, then the references
kept in the tree.

## RDMA

- [Efficient RDMA Communication Protocols (2022)](https://arxiv.org/pdf/2212.09134)
- [Design Guidelines for Correct, Efficient, and Scalable Synchronization using One-Sided RDMA (2023)](https://doi.org/10.1145/3589276)
- *RDMA Communication Patterns* (2020): citation only, no URL on file.

## XDP / eBPF

- [bpf_tail_calls (Cilium docs)](https://docs.cilium.io/en/latest/bpf/architecture/#tail-calls)
- [Multi-program XDP via `freplace`, LPC 2020 talk (slides PDF)](https://lpc.events/event/7/contributions/671/attachments/561/992/xdp-multiprog.pdf)

## Userspace schedulers (low-tail-latency RPC context)

No URL is on file for these.

- Shenango (NSDI 2019): *Achieving High CPU Efficiency for Latency-sensitive Datacenter Workloads*.
- Caladan (OSDI 2020): *Mitigating Interference at Microsecond Timescale*.
- eRPC.
- Shinjuku (NSDI 2019).
- *Efficient Scheduling Policies for Microsecond-Scale Tasks* (2022).
- ghOSt (2021).

## Distributed-algorithms reference (in-tree)

[Algorithms](algorithms.md) maps each of these to the commpass primitives.

- [`algos/vr-multipaxos/`](https://github.com/swystems/commpass/tree/main/algos/vr-multipaxos):
  pseudocode and PDFs for Viewstamped Replication / Multi-Paxos.
- [`algos/fd/`](https://github.com/swystems/commpass/tree/main/algos/fd):
  pseudocode and PDF for the Ukharon failure detector.
- [`algos/fide/`](https://github.com/swystems/commpass/tree/main/algos/fide):
  the FiDe paper.
- [`algos/dsm/`](https://github.com/swystems/commpass/tree/main/algos/dsm):
  the SWARM paper.
