/* SPDX-License-Identifier: MPL-2.0 */
#include "hardware.h"

#include <proto/exec.h>
#include <proto/pcie.h>
#include <stdio.h>

struct Library* PCIEBase;

static struct pci_dev* findVirtioNet(void)
{
    static const UWORD identifiers[] = {VIRTIO_NET_MODERN, VIRTIO_NET_TRANSITIONAL};

    for (unsigned id = 0; id < sizeof(identifiers) / sizeof(*identifiers); ++id) {
        struct pci_dev* board = NULL;

        while ((board = pci_find_device(VIRTIO_VENDOR, identifiers[id], board))) {
            if (isVirtioNet(PCIEBase, board)) {
                return board;
            }
        }
    }

    return NULL;
}

int main(void)
{
    PCIEBase = OpenLibrary("pcie.library", 2);
    if (!PCIEBase) {
        PCIEBase = OpenLibrary("bcmpcie.library", 2);
    }

    if (!PCIEBase) {
        return 20;
    }

    struct VirtioHardware nic = {0};
    struct pci_dev* device = findVirtioNet();
    struct VirtioLink link;
    BOOL ok = openVirtio(&nic, PCIEBase, device) && readVirtioLink(&nic, &link);

    if (ok) {
        printf("%04x:%04x MAC %02x:%02x:%02x:%02x:%02x:%02x\n", device->vendor, device->device, nic.mac[0], nic.mac[1],
            nic.mac[2], nic.mac[3], nic.mac[4], nic.mac[5]);
        if (!link.reported) {
            puts("Link status not reported by the device");
        } else {
            puts(link.up ? "Link up" : "Link down");
        }
    } else if (!device) {
        puts("No virtio-net device found");
    } else {
        puts("Virtio-net device busy or unusable (in use by virtionet.device?)");
    }

    closeVirtio(&nic);
    CloseLibrary(PCIEBase);
    return ok ? 0 : 20;
}
