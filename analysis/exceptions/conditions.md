The conditions the loop meets and survives are counted, never thrown:
`backends::Backend::stats()` is a struct of `std::uint64_t` the loop thread
reads, and `Commpass::run()` logs it at its return.

| counter | what it counts |
|---|---|
| `stragglers` | bootstrap datagrams that reached the data port after discovery: a late hello or an exchange retransmit on the port the data plane shares with them (UDP) |
| `foreign` | bytes a receive path dropped. The causes: no frame header, a length past the bytes received, a sender outside the cluster or not the endpoint's, a UD datagram from a queue pair nobody announced |
| `foreign_completions` | RDMA send-queue completions nobody awaited: a passive READ's with no `RemoteMemory::read` waiting for it (a caller's bug) |
| `send_drains` | RDMA: drains of the send completion queue. The head of a post drains once per batch or on a low pool. A poll drains while a one-sided operation is outstanding, or once in the first idle poll after a post. The blocking verbs drain too. |
| `send_drops` | transmits the backend refused now (`send`, `broadcast`, `multicast` returned `false`); the frame is dropped and its slot freed. On UDP: a `sendto` that came back with `EAGAIN`, `ENOBUFS`, `ENOMEM`, `ENETUNREACH`, `EHOSTUNREACH`, `ENETDOWN`, `EPERM`, `ECONNREFUSED`, `EMSGSIZE` or `EINTR` twice. On AF_XDP: a transmit ring still full after one completion pass. On RDMA: a post the device refused. |
| `send_errors` | RDMA send or re-send completions with an error status (a flushed or retried-out work request to a dead peer, Appendix C.2): the slot freed, the peer marked unreachable |
| `receive_errors` | receive completions with an error status (RDMA: the slot re-posted, nothing delivered) or receive syscall errors the loop recovered from (UDP: `ECONNREFUSED`, `ENETDOWN`, `ENOMEM`, `ENOBUFS` from `recvmmsg`) |
| `unreachable_marks` | peers marked unreachable by a completion that named them dead (not by the application's `set_reachable`) |
| `tx_wakeups_refused` | AF_XDP: TX wake-ups the kernel refused for a moment (`EAGAIN`, `EBUSY`, `ENOBUFS`, `ENETDOWN`: the queue busy, a buffer short, the link in a flap). The socket retries at its next poll or before the loop blocks, at most every 100 µs, until the kernel takes it. `EAGAIN`, `ENOBUFS` and `ENETDOWN` leave the frames in the ring for the retry; `EBUSY` means the device dropped them. A streak of a second is said once at WARNING. |
| `leaked_releases` | a `net::Held` destroyed off the loop thread. The slot is not released, because the pools of the backend belong to the loop thread. The leak is counted and logged at exit. |
