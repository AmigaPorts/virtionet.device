// SPDX-License-Identifier: MPL-2.0
// Compile with the AmigaOS 4 SDK and link with src/transport.c and src/hardware.c.
#include "transport.h"
#include "virtio.h"
#include <interfaces/pcie.h>

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c))                                                                                                      \
            return __LINE__;                                                                                           \
    } while (0)
static struct VirtioHardware nic;
static UWORD doorbells[2];
static ULONG notifications[2];
static UBYTE common[64], config[8] = {2, 0, 0, 0, 0, 1};
static ULONG feature_page;
static UWORD selected;
static BOOL enabled[2];
static BOOL incorrect_setup;

static UBYTE APICALL readByte(struct PCIEIFace* self, APTR addr)
{
    (void)self;
    return *(UBYTE*)addr;
}

static void APICALL writeByte(struct PCIEIFace* self, UBYTE value, APTR addr)
{
    (void)self;
    if (addr == common + VIRTIO_COMMON_STATUS && value == 0) {
        enabled[0] = enabled[1] = FALSE;
    }
    *(UBYTE*)addr = value;
}

static ULONG APICALL readLong(struct PCIEIFace* self, APTR addr)
{
    (void)self;
    if (addr != common + VIRTIO_COMMON_DEVICE_FEATURE) {
        return 0;
    }
    return feature_page == 1 ? VIRTIO_F_VERSION_1_HIGH : VIRTIO_NET_F_MAC;
}

static void APICALL writeLong(struct PCIEIFace* self, ULONG value, APTR addr)
{
    (void)self;
    if (addr == common + VIRTIO_COMMON_DEVICE_FEATURE_SELECT) {
        feature_page = value;
    }
}

static UWORD APICALL readWord(struct PCIEIFace* self, APTR addr)
{
    (void)self;
    if (addr == common + VIRTIO_COMMON_NUM_QUEUES) {
        return 2;
    }
    if (addr == common + VIRTIO_COMMON_QUEUE_SIZE) {
        return VIRTIO_RING_COUNT;
    }
    if (addr == common + VIRTIO_COMMON_QUEUE_ENABLE) {
        return enabled[selected];
    }
    if (addr == common + VIRTIO_COMMON_QUEUE_NOTIFY_OFF) {
        return selected;
    }
    return VIRTIO_MSI_NO_VECTOR;
}
static UBYTE dma[VIRTIO_DMA_SIZE] __attribute__((aligned(4096)));

static void APICALL notify(struct PCIEIFace* self, UWORD value, APTR addr)
{
    if (addr == common + VIRTIO_COMMON_QUEUE_SELECT) {
        if (value >= 2) {
            incorrect_setup = TRUE;
            return;
        }
        selected = value;
    } else if (addr == common + VIRTIO_COMMON_QUEUE_MSIX_VECTOR || addr == common + VIRTIO_COMMON_MSIX_CONFIG) {
        incorrect_setup |= value != VIRTIO_MSI_NO_VECTOR;
    } else if (addr == common + VIRTIO_COMMON_QUEUE_ENABLE) {
        UBYTE* flags = selected ? nic.tx.avail : nic.rx.avail;
        incorrect_setup |= flags[0] != VIRTQ_AVAIL_F_NO_INTERRUPT || flags[1] != 0;
        enabled[selected] = value;
    } else if (self == nic.pci && value < 2 && addr == &doorbells[value]) {
        ++notifications[value];
    }
}

static void complete(struct VirtioQueue* queue, unsigned id, unsigned bytes)
{
    UWORD idx = __builtin_bswap16(*(UWORD*)(queue->used + VIRTQ_USED_IDX));
    ULONG* slot = (void*)(queue->used + VIRTQ_USED_RING + (idx % queue->size) * VIRTQ_USED_ELEM_SIZE);
    slot[0] = __builtin_bswap32(id);
    slot[1] = __builtin_bswap32(bytes);
    *(UWORD*)(queue->used + VIRTQ_USED_IDX) = __builtin_bswap16(idx + 1);
}

int main(void)
{
    static struct PCIEIFace pci = {.pci_outw = notify,
        .pci_inw = readWord,
        .pci_inl = readLong,
        .pci_outl = writeLong,
        .pci_inb = readByte,
        .pci_outb = writeByte};
    nic.pci = &pci;
    nic.bus_address = 0x100000;
    nic.dma = dma;
    nic.common = common;
    nic.config = config;
    nic.notify = (UBYTE*)doorbells;
    nic.notify_length = sizeof(doorbells);
    nic.notify_multiplier = sizeof(doorbells[0]);

    CHECK(virtioStart(&nic));
    CHECK(!incorrect_setup && enabled[0] && enabled[1] && nic.online && nic.link);
    CHECK(notifications[0] == 1 && notifications[1] == 0);
    CHECK(!virtioStart(&nic));
    CHECK(!virtioTransmit(&nic, 13));
    CHECK(!virtioTransmit(&nic, 1519));
    for (unsigned i = 0; i < 65538; ++i) {
        UBYTE* packet = NULL;
        unsigned index = i % VIRTIO_RING_COUNT;
        UBYTE* out = virtioTxBuffer(&nic, index);
        out[60] = 77;
        out[59] = 77;
        CHECK(virtioTransmit(&nic, 42));
        CHECK(out[59] == 0 && out[60] == 77);
        ULONG* d = (void*)(nic.tx.desc + index * VIRTQ_DESC_SIZE);
        CHECK(__builtin_bswap32(d[0]) == nic.bus_address + VIRTIO_TX_BUFFERS + index * VIRTIO_BUFFER_SIZE);
        CHECK(__builtin_bswap32(d[2]) == 60 + VIRTIO_NET_HEADER_SIZE);
        if (i & 1) {
            complete(&nic.tx, index, 0);
            CHECK(virtioTxCompleted(&nic) == 0);
            complete(&nic.tx, index - 1, 0);
            CHECK(virtioTxCompleted(&nic) == 2);
            nic.tx_consumer = (nic.tx_consumer + 2) % VIRTIO_RING_COUNT;
        }
        CHECK(virtioReceive(&nic, &packet) == -1);
        complete(&nic.rx, index, VIRTIO_NET_HEADER_SIZE + 1518);
        CHECK(virtioReceive(&nic, &packet) == 1518);
        CHECK(packet == dma + VIRTIO_RX_BUFFERS + index * VIRTIO_BUFFER_SIZE + VIRTIO_NET_HEADER_SIZE);
        CHECK(virtioReleaseReceive(&nic));
    }
    CHECK(nic.rx.used_index == 2 && nic.tx.used_index == 2);
    CHECK(notifications[0] == 65539 && notifications[1] == 65538);
    UBYTE* packet = NULL;
    complete(&nic.rx, VIRTIO_RING_COUNT, 32);
    CHECK(virtioReceive(&nic, &packet) == -2);
    CHECK(virtioStop(&nic) && !nic.online && !enabled[0] && !enabled[1]);
    CHECK(virtioStart(&nic) && !incorrect_setup);
    CHECK(nic.rx.used_index == 0 && nic.tx.used_index == 0);
    CHECK(virtioStop(&nic));
    return 0;
}
