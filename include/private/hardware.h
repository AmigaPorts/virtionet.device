/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/libraries.h>
#include <libraries/openpci.h>

#ifdef __amigaos4__
typedef struct PCIEIFace VNetPci;
#define VNET_PCI IPCIE
#else
typedef struct Library VNetPci;
#define VNET_PCI PCIEBase
#endif

enum {
    VIRTIO_VENDOR = 0x1af4,
    VIRTIO_NET_MODERN = 0x1041,
    VIRTIO_NET_TRANSITIONAL = 0x1000,
    VIRTIO_BAR_COUNT = 6,
};

struct VirtioQueue {
    UBYTE* desc;
    UBYTE* avail;
    UBYTE* used;
    ULONG bus_desc, bus_avail, bus_used;
    APTR notify;
    UWORD size, avail_index, used_index;
};

struct VirtioHardware {
    VNetPci* pci;
    struct pci_dev* device;
    struct Node owner;
    UBYTE* bars[VIRTIO_BAR_COUNT];
    ULONG bar_sizes[VIRTIO_BAR_COUNT];
    UBYTE* common;
    UBYTE* notify;
    UBYTE* isr;
    UBYTE* config;
    ULONG notify_multiplier;
    ULONG notify_length;
    ULONG features;
    UBYTE mac[6];
    UBYTE* dma;
    ULONG bus_address;
    BOOL online, engines, link, msix;
    UWORD queue_limit;
    struct VirtioQueue rx, tx;
    UWORD rx_current, tx_producer, tx_consumer;
    ULONG tx_done[2];
};

struct VirtioLink {
    BOOL up;
    BOOL reported;
};

BOOL isVirtioNet(VNetPci* pci, struct pci_dev* device);
BOOL openVirtio(struct VirtioHardware* nic, VNetPci* pci, struct pci_dev* device);
void closeVirtio(struct VirtioHardware* nic);
BOOL virtioReset(struct VirtioHardware* nic);
BOOL virtioNegotiate(struct VirtioHardware* nic);
BOOL readVirtioLink(const struct VirtioHardware* nic, struct VirtioLink* link);
