/* SPDX-License-Identifier: MPL-2.0
 * Virtio 1.x PCI transport discovery and feature negotiation follow the
 * OASIS Virtio specification, sections 3.1, 4.1 and 5.1.
 */
#include "hardware.h"
#include "virtio.h"

#include <libraries/pcitags.h>
#define __NOLIBBASE__
#include <proto/pcie.h>

enum {
    PCI_COMMAND = 0x04,
    PCI_STATUS = 0x06,
    PCI_SUBSYSTEM = 0x2e,
    PCI_CAPABILITIES = 0x34,
    PCI_STATUS_CAPABILITIES = 0x10,
    PCI_COMMAND_MEMORY = 0x02,
    PCI_CAP_VENDOR = 0x09,
    VIRTIO_SUBSYSTEM_NET = 1,
    RESET_POLLS = 100000
};

BOOL isVirtioNet(VNetPci* VNET_PCI, struct pci_dev* device)
{
    if (!device || device->vendor != VIRTIO_VENDOR) {
        return FALSE;
    }

    if (device->device == VIRTIO_NET_MODERN) {
        return TRUE;
    }

    return device->device == VIRTIO_NET_TRANSITIONAL &&
        pci_read_config_word(PCI_SUBSYSTEM, device) == VIRTIO_SUBSYSTEM_NET;
}

static UBYTE* mapBar(struct VirtioHardware* nic, unsigned bar, ULONG offset, ULONG length)
{
    VNetPci* VNET_PCI = nic->pci;

    if (bar >= VIRTIO_BAR_COUNT) {
        return NULL;
    }

    if (!nic->bars[bar]) {
        ULONG address = 0, size = 0, flags = 0;

        // pci_dev.base_size holds the raw BAR sizing mask, so ask for the decoded size instead.
        struct TagItem tags[] = {
            {PRM_MemoryAddr0 + bar, (ULONG)&address},
            {PRM_MemorySize0 + bar, (ULONG)&size},
            {PRM_MemoryFlags0 + bar, (ULONG)&flags},
            {TAG_DONE, 0},
        };

        if (GetBoardAttrsA(nic->device, tags) != 3 || !address || !size || (flags & 1)) {
            return NULL;
        }

#ifdef __amigaos4__
        // The native library already mapped the BAR, including any 64-bit bus address.
        if (size - 1 > ~0UL - address) {
            return NULL;
        }
        nic->bars[bar] = (UBYTE*)address;
#else
        ULONG bus = (ULONG)pci_logic_to_physic_addr((APTR)address, nic->device);

        nic->bars[bar] = bus ? ObtainPCIRegion(nic->device, bus, size) : NULL;
        if (!nic->bars[bar]) {
            return NULL;
        }
#endif
        nic->bar_sizes[bar] = size;
    }

    if (offset > nic->bar_sizes[bar] || length > nic->bar_sizes[bar] - offset) {
        return NULL;
    }

    return nic->bars[bar] + offset;
}

static BOOL findCapabilities(struct VirtioHardware* nic)
{
    VNetPci* VNET_PCI = nic->pci;
    struct pci_dev* device = nic->device;

    if (!(pci_read_config_word(PCI_STATUS, device) & PCI_STATUS_CAPABILITIES)) {
        return FALSE;
    }

    UBYTE position = pci_read_config_byte(PCI_CAPABILITIES, device) & ~3;

    // Bound the walk so a malformed list cannot loop forever.
    for (unsigned count = 0; position >= 0x40 && count < 48; ++count) {
        UBYTE id = pci_read_config_byte(position + VIRTIO_CAP_VENDOR, device);
        UBYTE next = pci_read_config_byte(position + VIRTIO_CAP_NEXT, device) & ~3;

        if (id == PCI_CAP_VENDOR) {
            UBYTE type = pci_read_config_byte(position + VIRTIO_CAP_TYPE, device);
            UBYTE bar = pci_read_config_byte(position + VIRTIO_CAP_BAR, device);
            ULONG offset = pci_read_config_long(position + VIRTIO_CAP_OFFSET, device);
            ULONG length = pci_read_config_long(position + VIRTIO_CAP_LENGTH, device);

            // The specification lets a device repeat a type; the first one is preferred.
            switch (type) {
                case VIRTIO_CAP_COMMON:
                    if (!nic->common && length >= VIRTIO_COMMON_SIZE) {
                        nic->common = mapBar(nic, bar, offset, length);
                    }
                    break;
                case VIRTIO_CAP_NOTIFY:
                    if (!nic->notify && length >= 2) {
                        nic->notify = mapBar(nic, bar, offset, length);
                        nic->notify_length = length;
                        nic->notify_multiplier = pci_read_config_long(position + VIRTIO_CAP_MULTIPLIER, device);
                    }
                    break;
                case VIRTIO_CAP_ISR:
                    if (!nic->isr && length >= 1) {
                        nic->isr = mapBar(nic, bar, offset, length);
                    }
                    break;
                case VIRTIO_CAP_DEVICE:
                    if (!nic->config && length >= VIRTIO_NET_CONFIG_STATUS + 2) {
                        nic->config = mapBar(nic, bar, offset, length);
                    }
                    break;
                default:
                    break;
            }
        }

        position = next;
    }

    return nic->common && nic->notify && nic->isr && nic->config;
}

static void setStatus(struct VirtioHardware* nic, UBYTE status)
{
    VNetPci* VNET_PCI = nic->pci;

    pci_outb(status, nic->common + VIRTIO_COMMON_STATUS);
}

static UBYTE getStatus(struct VirtioHardware* nic)
{
    VNetPci* VNET_PCI = nic->pci;

    return pci_inb(nic->common + VIRTIO_COMMON_STATUS);
}

BOOL virtioReset(struct VirtioHardware* nic)
{
    setStatus(nic, 0);

    for (unsigned i = 0; i < RESET_POLLS; ++i) {
        if (!getStatus(nic)) {
            return TRUE;
        }
    }

    return FALSE;
}

static ULONG readFeatures(struct VirtioHardware* nic, ULONG select)
{
    VNetPci* VNET_PCI = nic->pci;

    pci_outl(select, nic->common + VIRTIO_COMMON_DEVICE_FEATURE_SELECT);

    return pci_inl(nic->common + VIRTIO_COMMON_DEVICE_FEATURE);
}

static void writeFeatures(struct VirtioHardware* nic, ULONG select, ULONG features)
{
    VNetPci* VNET_PCI = nic->pci;

    pci_outl(select, nic->common + VIRTIO_COMMON_DRIVER_FEATURE_SELECT);
    pci_outl(features, nic->common + VIRTIO_COMMON_DRIVER_FEATURE);
}

BOOL virtioNegotiate(struct VirtioHardware* nic)
{
    VNetPci* VNET_PCI = nic->pci;

    if (!virtioReset(nic)) {
        return FALSE;
    }

    setStatus(nic, VIRTIO_STATUS_ACKNOWLEDGE);
    setStatus(nic, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    ULONG low = readFeatures(nic, 0);
    ULONG high = readFeatures(nic, 1);

    if (!(high & VIRTIO_F_VERSION_1_HIGH) || !(low & VIRTIO_NET_F_MAC)) {
        setStatus(nic, VIRTIO_STATUS_FAILED);
        return FALSE;
    }

    nic->features = low & (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS);
    writeFeatures(nic, 0, nic->features);
    writeFeatures(nic, 1, VIRTIO_F_VERSION_1_HIGH);
    setStatus(nic, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK);

    if (!(getStatus(nic) & VIRTIO_STATUS_FEATURES_OK)) {
        setStatus(nic, VIRTIO_STATUS_FAILED);
        return FALSE;
    }

    // Device configuration may change mid-read; retry until the generation is stable.
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        UBYTE generation = pci_inb(nic->common + VIRTIO_COMMON_CONFIG_GENERATION);

        for (unsigned i = 0; i < 6; ++i) {
            nic->mac[i] = pci_inb(nic->config + VIRTIO_NET_CONFIG_MAC + i);
        }

        if (generation == pci_inb(nic->common + VIRTIO_COMMON_CONFIG_GENERATION)) {
            return !(nic->mac[0] & 1) &&
                (nic->mac[0] | nic->mac[1] | nic->mac[2] | nic->mac[3] | nic->mac[4] | nic->mac[5]);
        }
    }

    return FALSE;
}

BOOL openVirtio(struct VirtioHardware* nic, VNetPci* VNET_PCI, struct pci_dev* device)
{
    if (!nic || nic->device || !VNET_PCI || !isVirtioNet(VNET_PCI, device) ||
        !(pci_read_config_word(PCI_COMMAND, device) & PCI_COMMAND_MEMORY)) {
        return FALSE;
    }

    nic->owner.ln_Name = "virtionet.device";
    struct TagItem owner[] = {
        {PRM_BoardOwner, (ULONG)&nic->owner},
        {TAG_DONE, 0},
    };

    if (!SetBoardAttrsA(device, owner)) {
        return FALSE;
    }

    nic->pci = VNET_PCI;
    nic->device = device;
    if (!findCapabilities(nic) || !virtioNegotiate(nic)) {
        closeVirtio(nic);
        return FALSE;
    }

    return TRUE;
}

void closeVirtio(struct VirtioHardware* nic)
{
    if (nic && nic->device) {
        VNetPci* VNET_PCI = nic->pci;

        if (nic->common) {
            virtioReset(nic);
        }

        for (unsigned i = 0; i < VIRTIO_BAR_COUNT; ++i) {
            if (nic->bars[i]) {
#ifndef __amigaos4__
                ReleasePCIRegion(nic->device, nic->bars[i]);
#endif
                nic->bars[i] = NULL;
            }
        }

        struct TagItem owner[] = {
            {PRM_BoardOwner, 0},
            {TAG_DONE, 0},
        };

        SetBoardAttrsA(nic->device, owner);
        nic->device = NULL;
        nic->common = nic->notify = nic->isr = nic->config = NULL;
    }
}

BOOL readVirtioLink(const struct VirtioHardware* nic, struct VirtioLink* link)
{
    if (!nic || !nic->config || !link) {
        return FALSE;
    }

    VNetPci* VNET_PCI = nic->pci;

    link->reported = !!(nic->features & VIRTIO_NET_F_STATUS);
    link->up = TRUE;
    if (link->reported) {
        UWORD status = pci_inw(nic->config + VIRTIO_NET_CONFIG_STATUS);

        if (status == 0xffff) {
            return FALSE;
        }

        link->up = !!(status & VIRTIO_NET_S_LINK_UP);
    }

    return TRUE;
}
