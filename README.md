# virtionet.device

A SANA-II Ethernet driver for virtio-net PCI devices (`1af4:1041`, or the
transitional `1af4:1000`) on AmigaOS 3.x. It uses pcie.library and targets
Emu68 PCs running in QEMU or another virtual machine.

Install `virtionet.device` in `DEVS:Networks/` and copy `NetInterfaces/VirtioNet`
to `DEVS:NetInterfaces/` for DHCP. `VirtioNetInfo` prints the device's MAC address
and link state when the driver is not running. Build with the m68k-amigaos
toolchain using `cmake -S . -B build` and `cmake --build build`.
See [sources and licensing](SOURCES.md).

In QEMU, add for example `-device virtio-net-pci,netdev=net0 -netdev user,id=net0`.
On Emu68's q35 target also pass `-cpu max,phys-bits=38` so firmware places the
device's 64-bit BAR where Emu68 can map it. The driver needs the virtio 1.x
(modern) interface and negotiates only the MAC address and link status features:
no offloads, no control queue, one queue pair.

## Testing

Tested on Emu68 (q35, x86_64) under QEMU with sana2loop's SanaInfo, SanaConform,
SanaSend and SanaDump, using both MSI-X and INTx interrupts: an ARP request to
QEMU's gateway was sent and its reply received.

With the default MSI-X interrupts it has also passed 600 checked pings across three
offline/online cycles, a check that pending reads complete in order, expunge with the
`ColdReboot()` vector restored, and a `ColdReboot()` with the device still online, where
QEMU's trace shows the device being reset and bus mastering turned off.

With Roadshow 1.15, using both MSI-X and INTx: DHCP, pings of 56 and 1472 data bytes, a
32 MB HTTP download and upload with matching SHA-256 sums, then `NetShutdown`,
`AddNetInterface` and a second matching download.

It has not been tested with other TCP/IP stacks.

## Development

Written with the help of Claude (Anthropic), which ported the virtio transport,
adapted the SANA-II layer and ran the tests above, under review by the maintainer.
