/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "hardware.h"
#include <stdint.h>

enum {
    VIRTIO_RING_COUNT = 64,
    VIRTIO_BUFFER_SIZE = 2048,
    // Each queue occupies one 4 KiB block: descriptors, then avail and used rings.
    VIRTIO_QUEUE_BYTES = 4096,
    VIRTIO_QUEUE_AVAIL = 1024,
    VIRTIO_QUEUE_USED = 2048,
    VIRTIO_RX_QUEUE = 0,
    VIRTIO_TX_QUEUE = VIRTIO_QUEUE_BYTES,
    VIRTIO_RX_BUFFERS = 2 * VIRTIO_QUEUE_BYTES,
    VIRTIO_TX_BUFFERS = VIRTIO_RX_BUFFERS + VIRTIO_RING_COUNT * VIRTIO_BUFFER_SIZE,
    VIRTIO_DMA_SIZE = VIRTIO_TX_BUFFERS + VIRTIO_RING_COUNT * VIRTIO_BUFFER_SIZE,
    VIRTIO_DMA_ALIGN = 4096
};

BOOL virtioStart(struct VirtioHardware* nic);
void virtioHalt(struct VirtioHardware* nic);
BOOL virtioStop(struct VirtioHardware* nic);
BOOL virtioUpdateLink(struct VirtioHardware* nic);
BOOL virtioInterrupt(struct VirtioHardware* nic);
BOOL virtioTransmit(struct VirtioHardware* nic, unsigned length);
unsigned virtioTxCompleted(struct VirtioHardware* nic);
int virtioReceive(struct VirtioHardware* nic, UBYTE** packet);
BOOL virtioReleaseReceive(struct VirtioHardware* nic);
UBYTE* virtioTxBuffer(struct VirtioHardware* nic, unsigned index);
