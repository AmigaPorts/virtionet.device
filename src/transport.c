/* SPDX-License-Identifier: MPL-2.0
 * Split virtqueue handling follows the OASIS Virtio 1.x specification,
 * sections 2.6 and 4.1.5. The transmit and receive rings each use one
 * descriptor per fixed DMA buffer; buffers start with the virtio-net header.
 */
#include "transport.h"
#include "virtio.h"

#define __NOLIBBASE__
#include <proto/pcie.h>

enum {
    ETHERNET_HEADER = 14,
    ETHERNET_MINIMUM = 60,
    ETHERNET_MAXIMUM = 1518,
};

static void putWord(UBYTE* address, UWORD value)
{
    *(volatile UWORD*)address = __builtin_bswap16(value);
}

static void putLong(UBYTE* address, ULONG value)
{
    *(volatile ULONG*)address = __builtin_bswap32(value);
}

static UWORD getWord(const UBYTE* address)
{
    return __builtin_bswap16(*(const volatile UWORD*)address);
}

static ULONG getLong(const UBYTE* address)
{
    return __builtin_bswap32(*(const volatile ULONG*)address);
}

static void writeWord(struct VirtioHardware* nic, ULONG reg, UWORD value)
{
    VNetPci* VNET_PCI = nic->pci;

    pci_outw(value, nic->common + reg);
}

static UWORD readWord(struct VirtioHardware* nic, ULONG reg)
{
    VNetPci* VNET_PCI = nic->pci;

    return pci_inw(nic->common + reg);
}

static void writeAddress(struct VirtioHardware* nic, ULONG reg, ULONG address)
{
    VNetPci* VNET_PCI = nic->pci;

    // 64-bit fields may be written as two 32-bit halves (Virtio 4.1.3.1).
    pci_outl(address, nic->common + reg);
    pci_outl(0, nic->common + reg + 4);
}

static void notifyQueue(struct VirtioHardware* nic, struct VirtioQueue* queue, UWORD index)
{
    VNetPci* VNET_PCI = nic->pci;

#ifdef __amigaos4__
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    pci_outw(index, queue->notify);
}

static void setDescriptor(struct VirtioQueue* queue, UWORD index, ULONG address, ULONG length, UWORD flags)
{
    UBYTE* descriptor = queue->desc + index * VIRTQ_DESC_SIZE;

    putLong(descriptor, address);
    putLong(descriptor + 4, 0);
    putLong(descriptor + 8, length);
    putWord(descriptor + 12, flags);
    putWord(descriptor + 14, 0);
}

static void makeAvailable(struct VirtioQueue* queue, UWORD index)
{
    putWord(queue->avail + VIRTQ_AVAIL_RING + (queue->avail_index % queue->size) * 2, index);
#ifdef __amigaos4__
    // Publish packet bytes and descriptors before handing the slot to the device.
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
    ++queue->avail_index;
    putWord(queue->avail + VIRTQ_AVAIL_IDX, queue->avail_index);
}

static UBYTE* rxBuffer(struct VirtioHardware* nic, unsigned index)
{
    return nic->dma + VIRTIO_RX_BUFFERS + index * VIRTIO_BUFFER_SIZE;
}

UBYTE* virtioTxBuffer(struct VirtioHardware* nic, unsigned index)
{
    return nic->dma + VIRTIO_TX_BUFFERS + index * VIRTIO_BUFFER_SIZE + VIRTIO_NET_HEADER_SIZE;
}

static BOOL setupQueue(struct VirtioHardware* nic, UWORD number, struct VirtioQueue* queue, ULONG offset)
{
    writeWord(nic, VIRTIO_COMMON_QUEUE_SELECT, number);

    UWORD maximum = readWord(nic, VIRTIO_COMMON_QUEUE_SIZE);
    UWORD size = VIRTIO_RING_COUNT;

    // Split queue sizes are powers of two; take the largest the device and the DMA layout allow.
    while (size > maximum) {
        size >>= 1;
    }
    if (size < 2 || readWord(nic, VIRTIO_COMMON_QUEUE_ENABLE)) {
        return FALSE;
    }

    queue->size = size;
    queue->desc = nic->dma + offset;
    queue->avail = queue->desc + VIRTIO_QUEUE_AVAIL;
    queue->used = queue->desc + VIRTIO_QUEUE_USED;
    queue->bus_desc = nic->bus_address + offset;
    queue->bus_avail = queue->bus_desc + VIRTIO_QUEUE_AVAIL;
    queue->bus_used = queue->bus_desc + VIRTIO_QUEUE_USED;
    queue->avail_index = 0;
    queue->used_index = 0;
    for (unsigned i = 0; i < VIRTIO_QUEUE_BYTES; ++i) {
        queue->desc[i] = 0;
    }

#ifdef __amigaos4__
    putWord(queue->avail, VIRTQ_AVAIL_F_NO_INTERRUPT);
#endif
    writeWord(nic, VIRTIO_COMMON_QUEUE_SIZE, size);
    writeAddress(nic, VIRTIO_COMMON_QUEUE_DESC, queue->bus_desc);
    writeAddress(nic, VIRTIO_COMMON_QUEUE_DRIVER, queue->bus_avail);
    writeAddress(nic, VIRTIO_COMMON_QUEUE_DEVICE, queue->bus_used);

    UWORD vector = nic->msix ? 0 : VIRTIO_MSI_NO_VECTOR;

    writeWord(nic, VIRTIO_COMMON_QUEUE_MSIX_VECTOR, vector);
    if (readWord(nic, VIRTIO_COMMON_QUEUE_MSIX_VECTOR) != vector) {
        return FALSE;
    }

    ULONG notify = (ULONG)readWord(nic, VIRTIO_COMMON_QUEUE_NOTIFY_OFF) * nic->notify_multiplier;

    // The 16-bit notify write must stay inside the mapped notification region.
    if (notify > nic->notify_length - 2) {
        return FALSE;
    }
    queue->notify = nic->notify + notify;
    writeWord(nic, VIRTIO_COMMON_QUEUE_ENABLE, 1);
    return TRUE;
}

BOOL virtioUpdateLink(struct VirtioHardware* nic)
{
    struct VirtioLink link;

    if (!readVirtioLink(nic, &link)) {
        return FALSE;
    }

    nic->link = link.up;
    return TRUE;
}

BOOL virtioInterrupt(struct VirtioHardware* nic)
{
    VNetPci* VNET_PCI = nic->pci;

    if (nic->msix) {
        return nic->online;
    }
    if (!nic->isr) {
        return FALSE;
    }

    // Reading the ISR status acknowledges and deasserts INTx (Virtio 4.1.4.5). Always read it,
    // even while going offline, or a shared level-triggered line stays asserted.
    return (pci_inb(nic->isr) & (VIRTIO_ISR_QUEUE | VIRTIO_ISR_CONFIG)) != 0;
}

// Stop the device on the way into a reset: register accesses only, with no waiting on
// timer.device, so this may run with interrupts disabled.
void virtioHalt(struct VirtioHardware* nic)
{
    if (!nic->device || !nic->common) {
        return;
    }

    VNetPci* VNET_PCI = nic->pci;

    nic->online = FALSE;
    (void)virtioReset(nic);

    // With bus mastering off the device cannot reach memory, even if the reset did not finish.
    pci_write_config_word(4, pci_read_config_word(4, nic->device) & ~4, nic->device);
}

BOOL virtioStop(struct VirtioHardware* nic)
{
    if (!nic->engines) {
        return TRUE;
    }

    nic->online = FALSE;

    // After a completed reset the device no longer accesses the rings (Virtio 2.4.1).
    if (!virtioReset(nic)) {
        return FALSE;
    }

    nic->engines = FALSE;
    return TRUE;
}

BOOL virtioStart(struct VirtioHardware* nic)
{
    VNetPci* VNET_PCI = nic->pci;

    if (!nic->dma || nic->engines) {
        return FALSE;
    }

    nic->engines = TRUE;
    if (!virtioNegotiate(nic)) {
        return FALSE;
    }

    // Link changes are polled once a second, so configuration changes need no vector.
    writeWord(nic, VIRTIO_COMMON_MSIX_CONFIG, VIRTIO_MSI_NO_VECTOR);
    if (readWord(nic, VIRTIO_COMMON_NUM_QUEUES) < 2 || !setupQueue(nic, VIRTIO_QUEUE_RX, &nic->rx, VIRTIO_RX_QUEUE) ||
        !setupQueue(nic, VIRTIO_QUEUE_TX, &nic->tx, VIRTIO_TX_QUEUE)) {
        pci_outb(VIRTIO_STATUS_FAILED, nic->common + VIRTIO_COMMON_STATUS);
        return FALSE;
    }

    for (UWORD i = 0; i < nic->rx.size; ++i) {
        ULONG bus = nic->bus_address + VIRTIO_RX_BUFFERS + i * VIRTIO_BUFFER_SIZE;

        setDescriptor(&nic->rx, i, bus, VIRTIO_BUFFER_SIZE, VIRTQ_DESC_F_WRITE);
        makeAvailable(&nic->rx, i);
    }

    nic->rx_current = 0;
    nic->tx_producer = 0;
    nic->tx_consumer = 0;
    nic->tx_done[0] = nic->tx_done[1] = 0;
    if (!virtioUpdateLink(nic)) {
        return FALSE;
    }

    pci_outb(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK,
        nic->common + VIRTIO_COMMON_STATUS);
    if (pci_inb(nic->common + VIRTIO_COMMON_STATUS) & (VIRTIO_STATUS_NEEDS_RESET | VIRTIO_STATUS_FAILED)) {
        return FALSE;
    }

    nic->online = TRUE;
    notifyQueue(nic, &nic->rx, VIRTIO_QUEUE_RX);
    return TRUE;
}

BOOL virtioTransmit(struct VirtioHardware* nic, unsigned length)
{
    struct VirtioQueue* queue = &nic->tx;
    UWORD slot = nic->tx_producer;

    if (!nic->online || (UWORD)(slot + 1) % queue->size == nic->tx_consumer || length < ETHERNET_HEADER ||
        length > ETHERNET_MAXIMUM) {
        return FALSE;
    }

    UBYTE* header = virtioTxBuffer(nic, slot) - VIRTIO_NET_HEADER_SIZE;

    for (unsigned i = 0; i < VIRTIO_NET_HEADER_SIZE; ++i) {
        header[i] = 0;
    }

    // The device sends exactly what it is given, so pad short frames here.
    for (; length < ETHERNET_MINIMUM; ++length) {
        header[VIRTIO_NET_HEADER_SIZE + length] = 0;
    }

    ULONG bus = nic->bus_address + VIRTIO_TX_BUFFERS + slot * VIRTIO_BUFFER_SIZE;

    nic->tx_done[slot / 32] &= ~(1UL << (slot & 31));
    setDescriptor(queue, slot, bus, VIRTIO_NET_HEADER_SIZE + length, 0);
    makeAvailable(queue, slot);
    nic->tx_producer = (slot + 1) % queue->size;
    notifyQueue(nic, queue, VIRTIO_QUEUE_TX);
    return TRUE;
}

unsigned virtioTxCompleted(struct VirtioHardware* nic)
{
    struct VirtioQueue* queue = &nic->tx;
    UWORD device = getWord(queue->used + VIRTQ_USED_IDX);

#ifdef __amigaos4__
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
    // The device may complete buffers out of order; record each, then report the in-order prefix.
    for (; queue->used_index != device; ++queue->used_index) {
        const UBYTE* element = queue->used + VIRTQ_USED_RING + (queue->used_index % queue->size) * VIRTQ_USED_ELEM_SIZE;
        ULONG slot = getLong(element);

        if (slot < queue->size) {
            nic->tx_done[slot / 32] |= 1UL << (slot & 31);
        }
    }

    unsigned count = 0;

    for (UWORD i = nic->tx_consumer; i != nic->tx_producer; i = (i + 1) % queue->size) {
        if (!(nic->tx_done[i / 32] & (1UL << (i & 31)))) {
            break;
        }
        nic->tx_done[i / 32] &= ~(1UL << (i & 31));
        ++count;
    }

    return count;
}

int virtioReceive(struct VirtioHardware* nic, UBYTE** packet)
{
    struct VirtioQueue* queue = &nic->rx;

    if (queue->used_index == getWord(queue->used + VIRTQ_USED_IDX)) {
        return -1;
    }

#ifdef __amigaos4__
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
    const UBYTE* element = queue->used + VIRTQ_USED_RING + (queue->used_index % queue->size) * VIRTQ_USED_ELEM_SIZE;
    ULONG slot = getLong(element);
    ULONG length = getLong(element + 4);

    if (slot >= queue->size) {
        return -2;
    }

    nic->rx_current = slot;
    *packet = rxBuffer(nic, slot) + VIRTIO_NET_HEADER_SIZE;
    if (length < VIRTIO_NET_HEADER_SIZE + ETHERNET_HEADER || length > VIRTIO_NET_HEADER_SIZE + ETHERNET_MAXIMUM) {
        return 0;
    }

    return (int)(length - VIRTIO_NET_HEADER_SIZE);
}

BOOL virtioReleaseReceive(struct VirtioHardware* nic)
{
    struct VirtioQueue* queue = &nic->rx;

    setDescriptor(queue, nic->rx_current, nic->bus_address + VIRTIO_RX_BUFFERS + nic->rx_current * VIRTIO_BUFFER_SIZE,
        VIRTIO_BUFFER_SIZE, VIRTQ_DESC_F_WRITE);
    makeAvailable(queue, nic->rx_current);
    ++queue->used_index;
    notifyQueue(nic, queue, VIRTIO_QUEUE_RX);
    return TRUE;
}
