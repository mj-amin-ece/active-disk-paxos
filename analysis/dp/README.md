# The Disk Paxos bonus

The bonus of the distributed systems project of group L ([`DS_PROJECT.md`](../../DS_PROJECT.md)). It is the
protocol of the other group, Disk Paxos (Gafni and Lamport, 2003), implemented and tested on the same register API.
The protocol is [`examples/protocols/disk_paxos_core.h`](../../examples/protocols/disk_paxos_core.h), its tests
[`examples/protocols/tests/disk_paxos_test.cpp`](../../examples/protocols/tests/disk_paxos_test.cpp), and its
benchmark [`examples/dp_ycsb.cpp`](../../examples/dp_ycsb.cpp).

| File | What it does |
|---|---|
| `mutate.py` | the mutation testing of the core: each mutation alone, every `DiskPaxos*` test in a process of its own |
| `compare.sh` | on the loopback, Disk Paxos against Active Disk Paxos, one and two clients, three runs of each point |

## The design in short

The disks are the member nodes, and each client owns one block per disk: a key is one register per client, with a
replica slot on every member. A ballot has two phases, and each is two rounds. The client writes its block to every
disk and waits for a majority to acknowledge. Then it reads every other client's block from exactly those disks, and
waits for all of those reads. A block with a higher ballot aborts. One ballot runs per operation, over the (tag,
value) state of the register, with the APPLY rule of the Active Disk Paxos register. Out of scope: recovery after a
client restart, and the refresh, catch-up and landing prediction of the Active Disk Paxos register.

## Running it

```sh
cmake --build --preset debug --target commpass_protocols_test
./build/debug/examples/protocols/commpass_protocols_test --gtest_filter='DiskPaxos*'
python3 analysis/dp/mutate.py > report/generated/local-dp-mutations.txt
cmake --build --preset release --target dp_ycsb adp_ycsb
bash analysis/dp/compare.sh > report/generated/local-dp-comparison.txt
python3 report/make_tables.py results/adp/local/adp-local.csv
```

The mutation run and the comparison write the raw files the report quotes. The last step writes the comparison's
table, `report/generated/local-dp-comparison.tex`, which the report includes.
