# ansible/roles/nic_tuning

The NIC/CPU tuning that the commpass cluster (`commpass/tune.yaml`) and the
Electrode baseline (`electrode/configure.yaml`) both apply. One role tunes the
two systems, so the latency comparison stands on equal footing. The caller
detects the interface bearing `cluster_ip` and passes it; the role reads
nothing from the inventory.

| variable | meaning | default |
|---|---|---|
| `nic_tuning_iface` | the interface to tune (required) | `""` |
| `nic_tuning_state` | `tuned` applies the tuning; `default` restores the recorded stock state | `tuned` |
| `nic_tuning_queues` | `single`: one combined channel and every NIC IRQ on CPU 0 (a replica; every commpass node). `spread`: up to sixteen combined channels and the IRQs round-robin over sixteen cores (Electrode's client, one OS thread per logical client). | `single` |
| `nic_tuning_mtu` | the MTU the tuned state sets | `3000` |
| `nic_tuning_record` | the stock state, written the first time `tuned` changes a node and never overwritten; what `default` restores | `/var/lib/commpass/tune-default.json` |
| `nic_tuning_state_file` | the last state applied; `commpass/capabilities.yaml` reads it into the scenario matrix's header | `/var/lib/commpass/tune-state` |

The tuned state:

- the socket and backlog sysctls raised (rmem/wmem 32 MB default, 128 MB max,
  backlog 300k);
- the MTU;
- interrupt coalescing off, the usecs and frames in one `ethtool -C`, the
  adaptive switches in another;
- the queues and IRQs as `nic_tuning_queues` says;
- irqbalance stopped;
- the performance governor.

Coalescing takes two commands because a NIC that lacks a parameter rejects the
request that names it. So mlx4 takes the first and not the second, and the
probe's `rx-usecs/frames` column shows what each NIC took.

The `default` state is whatever the record holds, queue counts included. A
node without a record is refused, because it was tuned before the record
existed. Reboot it (ethtool settings do not survive a reboot) and run the play
again. Like the Electrode README's tuning this is not persistent across
reboots; run it only while the cluster is idle (no XDP program attached, no
run in flight). A NIC without channel or coalescing information (`virtio_net`
on the test VM) takes the rest of the tuning: the ethtool tasks report nothing
instead of failing.

Tests: `uv --project cloudlab run pytest -q cloudlab/tests/test_tune.py` (the
plays include the role and tune nothing by hand; the record precedes the first
change; `default` refuses without a record; a syntax check of both plays).
