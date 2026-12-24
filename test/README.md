# Testing socket_vmnet

## Performance testing

You can run performance tests using the perf.sh script.

```console
% test/perf.sh
Usage test/perf.sh command [options]

Commands:
  create          create test vms
  delete          delete test vms
  run             run benchmarks

Options:
  -c COUNT        number of vms
  -t SECONDS      time in seconds to transmit for (default 30)
  -v VM_TYPE      lima vmType [vz, qemu] (default vz)
  -b IFACE        if set, use lima bridged network with IFACE
  -o OUT_DIR      output directory (default perf.out)
```

### Example run

Create test vms:

```console
test/perf.sh create -c 3 2>perf.log
```

Run all tests with shared and bridged modes, vz and qemu vm type,
using 1, 2, and 3 vms:

```bash
for v in vz qemu; do
    for c in $(seq 3); do
        test/perf.sh run -c $c -v $v 2>>perf.log
        test/perf.sh run -c $c -v $v -b en10 2>>perf.log
    done
done
```

Delete the test vms:

```console
test/perf.sh delete -c 3 2>>perf.log
```

This creates the following results:

```console
% tree test/perf.out
test/perf.out
├── bridged-qemu-1
│   ├── host-to-vm.json
│   └── vm-to-host.json
├── bridged-qemu-2
│   ├── host-to-vm.json
│   ├── vm-to-host.json
│   └── vm-to-vm.json
├── bridged-qemu-3
│   ├── host-to-vm.json
│   ├── vm-to-host.json
│   └── vm-to-vm.json
...
```

You can create reports like this:

```console
% for c in 1 2 3; do
    result="test/perf.out/shared-vz-$c/host-to-vm.json"
    gbits_per_second=$(jq -r '.end.sum_received.bits_per_second / 1000000000' < "$result")
    printf "%d vms: %.2f Gbits/s\n" $c $gbits_per_second
done
1 vms: 2.35 Gbits/s
2 vms: 1.83 Gbits/s
3 vms: 1.15 Gbits/s
```

## QEMU socket benchmark

Run `make test.bench` to build `socket_vmnet_bench` and run its
`--self-test`. A private UNIX socket echoes 10,000 frames each at 64, 512
and 1500 bytes. Both ends check counts, bytes and sequence numbers.
This needs no privileges, vmnet or VM. The binary is not installed.

For a longer plain socket baseline, start a one-connection listener and
run the sender in another terminal. Omit `--echo` for one-way traffic.

```console
% ./socket_vmnet_bench --listen /tmp/bench.sock --echo
% ./socket_vmnet_bench --time 10 /tmp/bench.sock
```

For the live test, use an isolated shared network. The sender generates
broadcast IPv4/UDP traffic at line rate. Start the daemon in one terminal
and run the benchmark as a user with socket access in another.

```console
% sudo socket_vmnet --vmnet-mode=shared /var/run/socket_vmnet
% ./socket_vmnet_bench --time 10 /var/run/socket_vmnet
```

The sender writes 1500-byte Ethernet frames for 10 seconds by default.
A separate thread drains incoming traffic. Wire rates include the four-byte
QEMU length prefix. Payload rates and byte counts cover the Ethernet frame
including its headers. Use `--packets 100000` instead of `--time 10` for
a fixed frame count in either direction.

To measure incoming frames only, run this while another source sends traffic
visible to the socket.

```console
% ./socket_vmnet_bench --recv --time 10 /var/run/socket_vmnet
```

The receiver reports sequence discontinuities for benchmark traffic.
Use one sender for this check. The daemon also forwards frames directly
between clients, so a second sender on the same socket can exercise that
path without measuring delivery from vmnet.

### Comparing macOS versions

Repeat the self-test and live test on the same hardware with macOS 14.7.1
and 15.x. Compare rates across versions for the same frame size and mode.

- If only the live test slows down, investigate socket_vmnet and vmnet.
- If both slow down, investigate the shared UNIX socket path in the OS.
- If both stay flat while the VM tests slow down, investigate Lima and QEMU.

These comparisons narrow the search. A successful socket write alone
does not establish that vmnet delivered the frame.
