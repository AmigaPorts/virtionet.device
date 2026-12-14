/* SPDX-License-Identifier: MPL-2.0 */
#include "device.h"

#include <libraries/pci_constants.h>
#include <libraries/pcitags.h>

#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/pcie.h>

#ifndef __amigaos4__
static ULONG interruptServer(ULONG irq asm("d0"), struct VNetUnit* unit asm("a1"), struct ExecBase* SysBase asm("a6"))
{
    (void)irq;
    if (!virtioInterrupt(&unit->hardware)) {
        return 0;
    }
    Signal(unitWorker(unit), 1UL << unit->irq_signal);
    return 1;
}
#endif

BOOL closeHardware(struct VNetUnit* unit)
{
#ifndef __amigaos4__
    VNET_EXEC(unit->base);
#endif
    VNetPci* VNET_PCI = unit->base->pci_base;
    struct VirtioHardware* nic = &unit->hardware;

    if (!virtioStop(nic)) {
        return FALSE;
    }

#ifndef __amigaos4__
    if (unit->server) {
        RemIntVectorServer(unit->board, 0, &unit->interrupt);
        unit->server = FALSE;
    }
    if (unit->vectors) {
        FreeIntVectors(unit->board);
        unit->vectors = FALSE;
    }
    if (unit->irq_signal >= 0) {
        FreeSignal(unit->irq_signal);
        unit->irq_signal = -1;
    }
#endif
    if (nic->device) {
        // Reset the device before its rings are freed.
        closeVirtio(nic);
        pci_write_config_word(4, unit->saved_command, unit->board);
    }
    if (unit->allocation) {
        ReleaseDMAMemoryForBoard(unit->board, unit->allocation, VIRTIO_DMA_SIZE + VIRTIO_DMA_ALIGN - 1);
        unit->allocation = NULL;
        nic->dma = NULL;
    }
    return TRUE;
}

BOOL openHardware(struct VNetUnit* unit)
{
#ifndef __amigaos4__
    VNET_EXEC(unit->base);
#endif
    VNetPci* VNET_PCI = unit->base->pci_base;
    struct VirtioHardware* nic = &unit->hardware;

    unit->irq_signal = -1;
    unit->saved_command = pci_read_config_word(4, unit->board);
    if (!openVirtio(nic, VNET_PCI, unit->board)) {
        return FALSE;
    }

    if (!virtioUpdateLink(nic)) {
        return FALSE;
    }
    unit->allocation = AllocateDMAMemoryForBoard(unit->board, VIRTIO_DMA_SIZE + VIRTIO_DMA_ALIGN - 1, MEM_NONCACHEABLE);
    if (!unit->allocation) {
        return FALSE;
    }
    ULONG bus = (ULONG)pci_logic_to_physic_addr(unit->allocation, unit->board);
    ULONG adjustment = (0UL - bus) & (VIRTIO_DMA_ALIGN - 1);
    ULONG last = adjustment + VIRTIO_DMA_SIZE - 1;

    // The rings and buffers are addressed as one bus-contiguous block.
    if (!bus || bus > ~0UL - last ||
        (ULONG)pci_logic_to_physic_addr(unit->allocation + last, unit->board) != bus + last) {
        return FALSE;
    }
    nic->dma = unit->allocation + adjustment;
    nic->bus_address = bus + adjustment;

#ifdef __amigaos4__
    // Classic has no PCI interrupt route to Exec. Keep INTx masked while polling the rings.
    enum { PCI_COMMAND = 4, PCI_NO_INTX = 0x400 };
    UWORD command = unit->saved_command | PCI_NO_INTX;

    pci_write_config_word(PCI_COMMAND, command, unit->board);
    if (pci_read_config_word(PCI_COMMAND, unit->board) != command) {
        return FALSE;
    }
#else
    unit->irq_signal = AllocSignal(-1);
    if (unit->irq_signal < 0 || AllocIntVectors(unit->board, 1, 1, PCI_IRQ_MSIX | PCI_IRQ_INTX) != 1) {
        return FALSE;
    }
    unit->vectors = TRUE;
    nic->msix = GetIntVectorType(unit->board) == PCI_IRQ_MSIX;
    unit->interrupt.is_Node.ln_Type = NT_INTERRUPT;
    unit->interrupt.is_Node.ln_Name = (char*)deviceName;
    unit->interrupt.is_Data = unit;
    unit->interrupt.is_Code = (void*)interruptServer;
    if (AddIntVectorServer(unit->board, 0, &unit->interrupt) != PCIE_OK) {
        return FALSE;
    }
    unit->server = TRUE;
#endif

    copyBytes(unit->address, nic->mac, 6);
    return pci_set_master(unit->board);
}
