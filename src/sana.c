/* SPDX-License-Identifier: MPL-2.0 */
#include "device.h"

#include <devices/newstyle.h>
#include <exec/errors.h>

#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/timer.h>

static const UWORD commands[] = {NSCMD_DEVICEQUERY, CMD_READ, CMD_WRITE, CMD_FLUSH, S2_DEVICEQUERY,
    S2_GETSTATIONADDRESS, S2_CONFIGINTERFACE, S2_ADDMULTICASTADDRESS, S2_DELMULTICASTADDRESS, S2_ADDMULTICASTADDRESSES,
    S2_DELMULTICASTADDRESSES, S2_MULTICAST, S2_BROADCAST, S2_TRACKTYPE, S2_UNTRACKTYPE, S2_GETTYPESTATS,
    S2_GETSPECIALSTATS, S2_GETGLOBALSTATS, S2_ONEVENT, S2_READORPHAN, S2_ONLINE, S2_OFFLINE,
#ifdef __amigaos4__
    S2_SANA2HOOK,
#endif
    0};

static int compareAddress(const UBYTE* left, const UBYTE* right)
{
    for (unsigned i = 0; i < 6; ++i) {
        if (left[i] != right[i]) {
            return left[i] < right[i] ? -1 : 1;
        }
    }
    return 0;
}

static ULONG packetType(ULONG type)
{
    return type <= 1500 ? 0 : type;
}

static struct VNetType* findType(struct VNetOpener* opener, ULONG type)
{
    for (struct Node* node = opener->types.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct VNetType* entry = (void*)node;

        if (entry->type == packetType(type)) {
            return entry;
        }
    }
    return NULL;
}

static void accountPacket(struct VNetUnit* unit, ULONG type, ULONG bytes, BOOL sent, BOOL dropped)
{
    for (struct Node* node = unit->openers.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct VNetType* entry = findType((void*)node, type);

        if (!entry) {
            continue;
        }
        if (dropped) {
            ++entry->stats.PacketsDropped;
        } else if (sent) {
            ++entry->stats.PacketsSent;
            entry->stats.BytesSent += bytes;
        } else {
            ++entry->stats.PacketsReceived;
            entry->stats.BytesReceived += bytes;
        }
    }
}

void reportEvents(struct VNetUnit* unit, ULONG events)
{
    VNET_EXEC(unit->base);

    Disable();
    struct Node* next;

    for (struct Node* node = unit->events.lh_Head; node->ln_Succ; node = next) {
        next = node->ln_Succ;
        struct IOSana2Req* request = (void*)node;
        ULONG matched = request->ios2_WireError & events;

        if (!matched) {
            continue;
        }
        Remove(node);
        replyRequest(unit, request, 0, matched);
    }
    Enable();
}

static BOOL multicastCommand(struct VNetUnit* unit, struct IOSana2Req* request)
{
    VNET_EXEC(unit->base);
    struct VNetOpener* opener = request->ios2_BufferManagement;
    UWORD command = request->ios2_Req.io_Command;
    BOOL range = command == S2_ADDMULTICASTADDRESSES || command == S2_DELMULTICASTADDRESSES;
    BOOL add = command == S2_ADDMULTICASTADDRESS || command == S2_ADDMULTICASTADDRESSES;
    // Range commands use SrcAddr as lower bound, DstAddr as upper bound.
    const UBYTE* first = request->ios2_SrcAddr;
    const UBYTE* last = range ? request->ios2_DstAddr : first;

    if (!(first[0] & 1) || !(last[0] & 1) || compareAddress(first, last) > 0) {
        request->ios2_Req.io_Error = S2ERR_BAD_ADDRESS;
        request->ios2_WireError = S2WERR_BAD_MULTICAST;
        return TRUE;
    }
    struct VNetMulticast* found = NULL;

    for (struct Node* node = opener->multicast.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct VNetMulticast* item = (void*)node;

        if (!compareAddress(first, item->first) && !compareAddress(last, item->last)) {
            found = item;
            break;
        }
    }
    if (add) {
        if (!found) {
            found = VNET_ALLOC(sizeof(*found));
            if (!found) {
                request->ios2_Req.io_Error = S2ERR_NO_RESOURCES;
                request->ios2_WireError = S2WERR_MULTICAST_FULL;
                return TRUE;
            }
            copyBytes(found->first, first, 6);
            copyBytes(found->last, last, 6);
            AddTail(&opener->multicast, &found->node);
        }
        ++found->references;
    } else if (!found) {
        request->ios2_Req.io_Error = S2ERR_BAD_ADDRESS;
        request->ios2_WireError = S2WERR_BAD_MULTICAST;
    } else if (!--found->references) {
        Remove(&found->node);
        VNET_FREE(found, sizeof(*found));
    }
    return TRUE;
}

static BOOL bringOnline(struct VNetUnit* unit, struct IOSana2Req* request)
{
    if (!unit->configured) {
        request->ios2_Req.io_Error = S2ERR_BAD_STATE;
        request->ios2_WireError = S2WERR_NOT_CONFIGURED;
        return TRUE;
    }
    if (unit->hardware.online) {
        return TRUE;
    }
    if (unit->failed || !virtioStart(&unit->hardware)) {
        virtioStop(&unit->hardware);
        request->ios2_Req.io_Error = S2ERR_OUTOFSERVICE;
        request->ios2_WireError = S2WERR_RCVREL_HDW_ERR;
        return TRUE;
    }
#ifdef __amigaos4__
    struct TimerIFace* ITimer = unit->timer_iface;
#else
    struct Library* TimerBase = (void*)unit->timer->tr_node.io_Device;
#endif

    for (unsigned i = 0; i < sizeof(unit->stats); ++i) {
        ((UBYTE*)&unit->stats)[i] = 0;
    }
    GetSysTime(&unit->stats.LastStart);
    for (struct Node* node = unit->openers.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct VNetOpener* opener = (void*)node;

        for (struct Node* t = opener->types.lh_Head; t->ln_Succ; t = t->ln_Succ) {
            struct VNetType* type = (void*)t;

            for (unsigned i = 0; i < sizeof(type->stats); ++i) {
                ((UBYTE*)&type->stats)[i] = 0;
            }
        }
    }
    unit->transmit_age = 0;
    reportEvents(unit, S2EVENT_ONLINE);
    if (unit->hardware.link) {
        reportEvents(unit, S2EVENT_CONNECT);
    }
    return TRUE;
}

BOOL performIO(struct VNetUnit* unit, struct IOSana2Req* request)
{
    VNET_EXEC(unit->base);

    if (request->ios2_Req.io_Command == NSCMD_DEVICEQUERY) {
        struct IOStdReq* standard = (void*)request;

        if (!standard->io_Data || standard->io_Length < sizeof(struct NSDeviceQueryResult)) {
            standard->io_Error = IOERR_BADLENGTH;
            return TRUE;
        }
        static const struct NSDeviceQueryResult result = {0, sizeof(result), NSDEVTYPE_SANA2, 0, (UWORD*)commands};

        copyBytes(standard->io_Data, &result, sizeof(result));
        standard->io_Actual = sizeof(result);
        return TRUE;
    }
    if (request->ios2_Req.io_Message.mn_Length < sizeof(*request)) {
        request->ios2_Req.io_Error = IOERR_BADLENGTH;
        return TRUE;
    }
    ULONG event_mask = request->ios2_WireError;

    request->ios2_WireError = 0;
    struct VNetOpener* opener = request->ios2_BufferManagement;

    if (!opener) {
        request->ios2_Req.io_Error = S2ERR_BAD_ARGUMENT;
        return TRUE;
    }
    struct List* pending = NULL;

#ifdef __amigaos4__
    UWORD command = request->ios2_Req.io_Command;
    if (command == S2_SANA2HOOK) {
        return installCopyHook(opener, request);
    }
    if (command == CMD_READ || command == CMD_WRITE || command == S2_MULTICAST || command == S2_BROADCAST ||
        command == S2_READORPHAN) {
        opener->io_started = TRUE;
    }
#endif
    switch (request->ios2_Req.io_Command) {
        case S2_DEVICEQUERY: {
            struct Sana2DeviceQuery* query = request->ios2_StatData;

            if (!query || query->SizeAvailable < 8) {
                goto bad_stat;
            }
            // The level-zero query ends at HardwareType. Some SDKs append RawMTU.
            const ULONG supported = offsetof(struct Sana2DeviceQuery, HardwareType) + sizeof(query->HardwareType);
            ULONG length = query->SizeAvailable < supported ? query->SizeAvailable : supported;
            struct Sana2DeviceQuery result = {
                .SizeAvailable = query->SizeAvailable,
                .SizeSupplied = length,
                .AddrFieldSize = 48,
                .MTU = 1500,
                // Virtio reports no line rate without VIRTIO_NET_F_SPEED_DUPLEX.
                .BPS = 1000000000,
                .HardwareType = S2WireType_Ethernet,
            };

            copyBytes(query, &result, length);
            break;
        }
        case S2_GETSTATIONADDRESS:
            copyBytes(request->ios2_SrcAddr, unit->address, 6);
            copyBytes(request->ios2_DstAddr, unit->hardware.mac, 6);
            break;
        case S2_CONFIGINTERFACE: {
            if (unit->configured) {
                request->ios2_Req.io_Error = S2ERR_BAD_STATE;
                request->ios2_WireError = S2WERR_IS_CONFIGURED;
                break;
            }
            // Without a control queue the device cannot filter, so any unicast address is used in software.
            if ((request->ios2_SrcAddr[0] & 1) ||
                !(request->ios2_SrcAddr[0] | request->ios2_SrcAddr[1] | request->ios2_SrcAddr[2] |
                    request->ios2_SrcAddr[3] | request->ios2_SrcAddr[4] | request->ios2_SrcAddr[5])) {
                request->ios2_Req.io_Error = S2ERR_BAD_ADDRESS;
                request->ios2_WireError = S2WERR_SRC_ADDRESS;
                break;
            }
            UBYTE previous[6];

            copyBytes(previous, unit->address, 6);
            copyBytes(unit->address, request->ios2_SrcAddr, 6);
            unit->configured = TRUE;
            bringOnline(unit, request);

            // Leave the unit unconfigured if it did not come online, so the client can retry.
            if (request->ios2_Req.io_Error) {
                unit->configured = FALSE;
                copyBytes(unit->address, previous, 6);
            }
            return TRUE;
        }
        case S2_ONLINE:
            return bringOnline(unit, request);
        case S2_OFFLINE:
            if (!virtioStop(&unit->hardware)) {
                unit->failed = TRUE;
                request->ios2_Req.io_Error = S2ERR_OUTOFSERVICE;
                request->ios2_WireError = S2WERR_RCVREL_HDW_ERR;
            }
            reportEvents(unit, S2EVENT_OFFLINE);
            // Queued commands such as a following S2_ONLINE, and event waiters, stay pending.
            flushRequests(unit, NULL, FLUSH_DATA, S2ERR_OUTOFSERVICE, S2WERR_UNIT_OFFLINE);
            break;
        case CMD_FLUSH:
            flushRequests(unit, NULL, FLUSH_DATA | FLUSH_EVENTS, IOERR_ABORTED, 0);
            break;
        case CMD_READ:
        case S2_READORPHAN:
            if (!unit->hardware.online) {
                goto offline;
            }
            if (!opener->receive || !request->ios2_Data) {
                goto bad_buffer;
            }
            pending = request->ios2_Req.io_Command == CMD_READ ? &unit->reads : &unit->orphans;
            break;
        case CMD_WRITE:
        case S2_BROADCAST:
        case S2_MULTICAST:
            if (!unit->hardware.online) {
                goto offline;
            }
            if (!opener->transmit || !request->ios2_Data) {
                goto bad_buffer;
            }
            if ((request->ios2_Req.io_Flags & SANA2IOF_RAW)
                    ? request->ios2_DataLength < 14 || request->ios2_DataLength > 1518
                    : request->ios2_DataLength > 1500) {
                request->ios2_Req.io_Error = S2ERR_MTU_EXCEEDED;
                break;
            }
            if (request->ios2_PacketType > 65535) {
                request->ios2_Req.io_Error = S2ERR_BAD_ARGUMENT;
                break;
            }
            if (request->ios2_Req.io_Command == S2_MULTICAST && !(request->ios2_DstAddr[0] & 1)) {
                request->ios2_Req.io_Error = S2ERR_BAD_ADDRESS;
                request->ios2_WireError = S2WERR_BAD_MULTICAST;
                break;
            }
            if (request->ios2_Req.io_Command == S2_BROADCAST) {
                for (unsigned i = 0; i < 6; ++i) {
                    request->ios2_DstAddr[i] = 255;
                }
            }
            pending = &unit->writes;
            break;
        case S2_ADDMULTICASTADDRESS:
        case S2_DELMULTICASTADDRESS:
        case S2_ADDMULTICASTADDRESSES:
        case S2_DELMULTICASTADDRESSES:
            return multicastCommand(unit, request);
        case S2_TRACKTYPE:
        case S2_UNTRACKTYPE:
        case S2_GETTYPESTATS: {
            struct VNetType* type = findType(opener, request->ios2_PacketType);

            if (request->ios2_Req.io_Command == S2_TRACKTYPE) {
                if (type) {
                    request->ios2_Req.io_Error = S2ERR_BAD_STATE;
                    request->ios2_WireError = S2WERR_ALREADY_TRACKED;
                    break;
                }
                type = VNET_ALLOC(sizeof(*type));
                if (!type) {
                    request->ios2_Req.io_Error = S2ERR_NO_RESOURCES;
                    break;
                }
                type->type = packetType(request->ios2_PacketType);
                AddTail(&opener->types, &type->node);
            } else if (!type) {
                request->ios2_Req.io_Error = S2ERR_BAD_STATE;
                request->ios2_WireError = S2WERR_NOT_TRACKED;
            } else if (request->ios2_Req.io_Command == S2_UNTRACKTYPE) {
                Remove(&type->node);
                VNET_FREE(type, sizeof(*type));
            } else if (!request->ios2_StatData) {
                goto bad_stat;
            } else {
                copyBytes(request->ios2_StatData, &type->stats, sizeof(type->stats));
            }
            break;
        }
        case S2_GETGLOBALSTATS:
            if (!request->ios2_StatData) {
                goto bad_stat;
            }
            copyBytes(request->ios2_StatData, &unit->stats, sizeof(unit->stats));
            break;
        case S2_GETSPECIALSTATS:
            if (!request->ios2_StatData) {
                goto bad_stat;
            }
            ((struct Sana2SpecialStatHeader*)request->ios2_StatData)->RecordCountSupplied = 0;
            break;
        case S2_ONEVENT: {
            ULONG supported = 0xff | S2EVENT_CONNECT | S2EVENT_DISCONNECT;

            if (!event_mask || (event_mask & ~supported)) {
                request->ios2_Req.io_Error = S2ERR_NOT_SUPPORTED;
                request->ios2_WireError = S2WERR_BAD_EVENT;
                break;
            }
            ULONG state = unit->hardware.online ? S2EVENT_ONLINE : S2EVENT_OFFLINE;

            if (event_mask & state) {
                request->ios2_WireError = event_mask & state;
                break;
            }
            request->ios2_WireError = event_mask;
            pending = &unit->events;
            break;
        }
        default:
            request->ios2_Req.io_Error = IOERR_NOCMD;
            break;
    }
    if (pending) {
        Disable();
        AddTail(pending, &request->ios2_Req.io_Message.mn_Node);
        Enable();
        return FALSE;
    }
    return TRUE;
offline:
    request->ios2_Req.io_Error = S2ERR_OUTOFSERVICE;
    request->ios2_WireError = S2WERR_UNIT_OFFLINE;
    return TRUE;
bad_buffer:
    request->ios2_Req.io_Error = S2ERR_BAD_ARGUMENT;
    request->ios2_WireError = S2WERR_BUFF_ERROR;
    return TRUE;
bad_stat:
    request->ios2_Req.io_Error = S2ERR_BAD_ARGUMENT;
    request->ios2_WireError = S2WERR_BAD_STATDATA;
    return TRUE;
}

static BOOL acceptsAddress(struct VNetUnit* unit, struct VNetOpener* opener, const UBYTE* address)
{
    static const UBYTE broadcast[] = {255, 255, 255, 255, 255, 255};

    if ((opener->flags & SANA2OPF_PROM) || !compareAddress(address, broadcast) ||
        !compareAddress(address, unit->address)) {
        return TRUE;
    }
    if (!(address[0] & 1)) {
        return FALSE;
    }
    for (struct Node* node = opener->multicast.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct VNetMulticast* range = (void*)node;

        if (compareAddress(address, range->first) >= 0 && compareAddress(address, range->last) <= 0) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL deliverPacket(struct VNetUnit* unit, struct VNetOpener* opener, struct List* list, UBYTE* packet,
    unsigned length, ULONG type, BOOL orphan)
{
    VNET_EXEC(unit->base);
    VNET_UTILITY(unit->base);
    unsigned rejected = 0;

    // Offer the frame to matching requests oldest first. Requests stay where they are unless
    // taken, so reads of other types and openers keep their order.
    for (;;) {
        unsigned skip = rejected;
        struct Node* node;

        Disable();
        for (node = list->lh_Head; node->ln_Succ; node = node->ln_Succ) {
            struct IOSana2Req* candidate = (void*)node;

            if (candidate->ios2_BufferManagement != opener ||
                (!orphan && packetType(candidate->ios2_PacketType) != packetType(type))) {
                continue;
            }
            if (!skip) {
                break;
            }
            --skip;
        }
        if (!node->ln_Succ) {
            Enable();
            return FALSE;
        }
        struct Node* previous = node->ln_Pred;
        struct IOSana2Req* request = (void*)node;

        Remove(node);
        unit->active = request;
        unit->aborted = FALSE;
        Enable();
        BOOL raw = request->ios2_Req.io_Flags & SANA2IOF_RAW;

        request->ios2_Req.io_Flags &= ~(SANA2IOF_BCAST | SANA2IOF_MCAST);
        if (packet[0] & 1) {
            BOOL broadcast = TRUE;

            for (unsigned i = 0; i < 6; ++i) {
                if (packet[i] != 255) {
                    broadcast = FALSE;
                }
            }
            request->ios2_Req.io_Flags |= broadcast ? SANA2IOF_BCAST : SANA2IOF_MCAST;
        }
        copyBytes(request->ios2_DstAddr, packet, 6);
        copyBytes(request->ios2_SrcAddr, packet + 6, 6);
        request->ios2_PacketType = type;
        request->ios2_DataLength = raw ? length : type <= 1500 ? type : length - 14;
        UBYTE* data = packet + (raw ? 0 : 14);
        BOOL accepted = orphan || !opener->filter || CallHookPkt(opener->filter, request, data);
#ifdef __amigaos4__
        BOOL copied = accepted && copyPacket(unit, request, S2_CopyToBuff, request->ios2_Data, data);
#else
        BOOL copied = accepted && opener->receive(request->ios2_Data, data, request->ios2_DataLength);
#endif

        Disable();
        unit->active = NULL;
        if (unit->aborted) {
            replyRequest(unit, request, IOERR_ABORTED, 0);
        } else if (!accepted) {
            // The filter declined: put the request back after its predecessor, which an
            // abort may have removed in the meantime.
            struct Node* after = NULL;

            for (struct Node* n = list->lh_Head; n->ln_Succ; n = n->ln_Succ) {
                if (n == previous) {
                    after = n;
                    break;
                }
            }
            Insert(list, node, after);
            ++rejected;
        } else {
            replyRequest(unit, request, copied ? 0 : S2ERR_NO_RESOURCES, copied ? 0 : S2WERR_BUFF_ERROR);
        }
        Enable();
        if (accepted) {
            if (!copied) {
                reportEvents(unit, S2EVENT_ERROR | S2EVENT_RX | S2EVENT_BUFF);
            }
            return TRUE;
        }
    }
}

void receivePackets(struct VNetUnit* unit)
{
    struct VirtioHardware* nic = &unit->hardware;
    // Bound each batch so a saturated link cannot starve control/abort requests.
    for (unsigned i = 0; i < VIRTIO_RING_COUNT; ++i) {
        UBYTE* packet;
        int length = virtioReceive(nic, &packet);

        if (length < 0) {
            if (length == -2) {
                unit->failed = TRUE;
            }
            break;
        }
        if (!length) {
            ++unit->stats.BadData;
        } else {
            ULONG type = (ULONG)packet[12] << 8 | packet[13];

            BOOL wanted = FALSE;

            // The device delivers every frame on the segment, so ignore those no opener accepts.
            for (struct Node* node = unit->openers.lh_Head; node->ln_Succ && !wanted; node = node->ln_Succ) {
                wanted = acceptsAddress(unit, (void*)node, packet);
            }
            if (!wanted) {
                // Not for this station.
            } else if (type <= 1500 && type > (ULONG)length - 14) {
                ++unit->stats.BadData;
            } else {
                ++unit->stats.PacketsReceived;
                BOOL known = FALSE;

                for (struct Node* node = unit->openers.lh_Head; node->ln_Succ; node = node->ln_Succ) {
                    struct VNetOpener* opener = (void*)node;

                    if (acceptsAddress(unit, opener, packet) &&
                        deliverPacket(unit, opener, &unit->reads, packet, length, type, FALSE)) {
                        known = TRUE;
                    }
                }
                accountPacket(unit, type, length, FALSE, !known);
                if (!known) {
                    ++unit->stats.UnknownTypesReceived;
                    for (struct Node* node = unit->openers.lh_Head; node->ln_Succ; node = node->ln_Succ) {
                        struct VNetOpener* opener = (void*)node;

                        if (acceptsAddress(unit, opener, packet) &&
                            deliverPacket(unit, opener, &unit->orphans, packet, length, type, TRUE)) {
                            known = TRUE;
                            break;
                        }
                    }
                }
            }
        }
        if (!virtioReleaseReceive(nic)) {
            unit->failed = TRUE;
            break;
        }
    }
}

void transmitPackets(struct VNetUnit* unit)
{
    VNET_EXEC(unit->base);
    struct VirtioHardware* nic = &unit->hardware;
    unsigned completed = virtioTxCompleted(nic);

    if (completed) {
        unit->transmit_age = 0;
    }
    while (completed--) {
        Disable();
        struct IOSana2Req* request = unit->transmit[nic->tx_consumer];

        unit->transmit[nic->tx_consumer] = NULL;
        nic->tx_consumer = (nic->tx_consumer + 1) % nic->tx.size;
        if (request) {
            ++unit->stats.PacketsSent;
            accountPacket(unit, request->ios2_PacketType,
                request->ios2_DataLength + ((request->ios2_Req.io_Flags & SANA2IOF_RAW) ? 0 : 14), TRUE, FALSE);
            replyRequest(unit, request, 0, 0);
        }
        Enable();
    }
    while (nic->link && (nic->tx_producer + 1) % nic->tx.size != nic->tx_consumer) {
        Disable();
        struct IOSana2Req* request = (void*)RemHead(&unit->writes);

        unit->active = request;
        unit->aborted = FALSE;
        Enable();
        if (!request) {
            break;
        }
#ifndef __amigaos4__
        struct VNetOpener* opener = request->ios2_BufferManagement;
#endif
        UBYTE* packet = virtioTxBuffer(nic, nic->tx_producer);
        BOOL raw = request->ios2_Req.io_Flags & SANA2IOF_RAW;

        if (!raw) {
            copyBytes(packet, request->ios2_DstAddr, 6);
            copyBytes(packet + 6, unit->address, 6);
            ULONG type = request->ios2_PacketType <= 1500 ? request->ios2_DataLength : request->ios2_PacketType;
            packet[12] = type >> 8;
            packet[13] = type;
        }
#ifdef __amigaos4__
        BOOL copied = copyPacket(unit, request, S2_CopyFromBuff, packet + (raw ? 0 : 14), request->ios2_Data);
#else
        BOOL copied = opener->transmit(packet + (raw ? 0 : 14), request->ios2_Data, request->ios2_DataLength);
#endif

        Disable();
        unit->active = NULL;
        unsigned index = nic->tx_producer;

        if (unit->aborted) {
            replyRequest(unit, request, IOERR_ABORTED, 0);
        } else if (!copied) {
            replyRequest(unit, request, S2ERR_NO_RESOURCES, S2WERR_BUFF_ERROR);
        } else {
            unit->transmit[index] = request;
            if (!virtioTransmit(nic, request->ios2_DataLength + (raw ? 0 : 14))) {
                unit->transmit[index] = NULL;
                replyRequest(unit, request, S2ERR_TX_FAILURE, S2WERR_RCVREL_HDW_ERR);
            }
        }
        Enable();
    }
}
