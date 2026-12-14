/* SPDX-License-Identifier: MPL-2.0 */
#include "device.h"

#include <exec/errors.h>

#define __NOLIBBASE__
#include <proto/exec.h>

void replyRequest(struct VNetUnit* unit, struct IOSana2Req* request, BYTE error, ULONG wire)
{
    VNET_EXEC(unit->base);

    request->ios2_Req.io_Error = error;
    if (request->ios2_Req.io_Message.mn_Length >= sizeof(*request)) {
        request->ios2_WireError = wire;
    }
    ReplyMsg(&request->ios2_Req.io_Message);
}

void flushRequests(struct VNetUnit* unit, struct VNetOpener* opener, ULONG which, BYTE error, ULONG wire)
{
    VNET_EXEC(unit->base);
    struct List* lists[] = {&unit->reads, &unit->writes, &unit->orphans, &unit->events, &unit->queue->mp_MsgList};
    static const ULONG kinds[] = {FLUSH_DATA, FLUSH_DATA, FLUSH_DATA, FLUSH_EVENTS, FLUSH_QUEUED};

    Disable();
    for (unsigned i = 0; i < sizeof(lists) / sizeof(*lists); ++i) {
        struct Node* next;

        if (!(which & kinds[i])) {
            continue;
        }

        for (struct Node* node = lists[i]->lh_Head; node->ln_Succ; node = next) {
            next = node->ln_Succ;
            struct IOSana2Req* request = (void*)node;

            if (opener &&
                (request->ios2_Req.io_Message.mn_Length < sizeof(*request) ||
                    request->ios2_BufferManagement != opener)) {
                continue;
            }
            Remove(node);
            replyRequest(unit, request, error, wire);
        }
    }
    for (unsigned i = 0; i < VIRTIO_RING_COUNT && (which & FLUSH_DATA); ++i) {
        struct IOSana2Req* request = unit->transmit[i];

        if (!request || (opener && request->ios2_BufferManagement != opener)) {
            continue;
        }
        unit->transmit[i] = NULL;
        replyRequest(unit, request, error, wire);
    }
    Enable();
}

#ifdef __amigaos4__
// Poll completions independently of the one-second link and transmit watchdog.
enum { POLLS_PER_SECOND = 250 };
#endif

static void startTick(struct VNetUnit* unit)
{
    VNET_EXEC(unit->base);

    unit->timer->tr_node.io_Command = TR_ADDREQUEST;
#ifdef __amigaos4__
    unit->timer->tr_time.tv_secs = 0;
    unit->timer->tr_time.tv_micro = 1000000 / POLLS_PER_SECOND;
#else
    unit->timer->tr_time.tv_secs = 1;
    unit->timer->tr_time.tv_micro = 0;
#endif
    SendIO(&unit->timer->tr_node);
}

#ifdef __amigaos4__
void unitTask(struct VNetUnit* unit)
{
    VNET_EXEC(unit->base);
    unsigned polls = 0;
    unit->worker = FindTask(NULL);
#else
void unitTask(void)
{
    struct ExecBase* SysBase = *(struct ExecBase**)4;
    struct VNetUnit* unit = FindTask(NULL)->tc_UserData;
#endif
    BOOL tick_pending = FALSE;

#ifdef __amigaos4__
    unit->queue = AllocSysObject(ASOT_PORT, NULL);
    unit->timer_port = AllocSysObject(ASOT_PORT, NULL);
#else
    unit->queue = CreateMsgPort();
    unit->timer_port = CreateMsgPort();
#endif
    if (!unit->queue || !unit->timer_port) {
        goto done;
    }
#ifdef __amigaos4__
    const struct TagItem timer_tags[] = {
        {ASOIOR_Size, sizeof(*unit->timer)}, {ASOIOR_ReplyPort, (ULONG)unit->timer_port}, {TAG_DONE, 0}};
    unit->timer = AllocSysObject(ASOT_IOREQUEST, timer_tags);
#else
    unit->timer = (void*)CreateIORequest(unit->timer_port, sizeof(*unit->timer));
#endif
    if (!unit->timer) {
        goto done;
    }
    if (OpenDevice(TIMERNAME, UNIT_MICROHZ, &unit->timer->tr_node, 0)) {
        unit->timer->tr_node.io_Device = NULL;
        goto done;
    }
#ifdef __amigaos4__
    unit->timer_iface =
        (struct TimerIFace*)GetInterface((struct Library*)unit->timer->tr_node.io_Device, "main", 1, NULL);
    if (!unit->timer_iface) {
        goto done;
    }
#endif
    // A setup failure is not latched: the task exits and the next OpenDevice retries.
    if (!openHardware(unit)) {
        goto done;
    }
    unit->ready = TRUE;
    Signal(unit->caller, unit->ready_signal);
    startTick(unit);
    tick_pending = TRUE;
    while (!unit->quit) {
        ULONG signals = (1UL << unit->queue->mp_SigBit) | (1UL << unit->timer_port->mp_SigBit) | SIGBREAKF_CTRL_C;
#ifndef __amigaos4__
        signals |= 1UL << unit->irq_signal;
#endif
        Wait(signals);
        ObtainSemaphore(&unit->semaphore);
        BOOL tick = CheckIO(&unit->timer->tr_node) != NULL;

        if (tick) {
            WaitIO(&unit->timer->tr_node);
            tick_pending = FALSE;
        }
        for (;;) {
            Disable();
            struct IOSana2Req* request = (void*)GetMsg(unit->queue);

            unit->active = request;
            unit->aborted = FALSE;
            Enable();
            if (!request) {
                break;
            }
            BOOL complete = performIO(unit, request);

            Disable();
            unit->active = NULL;
            if (unit->aborted) {
                if (!complete) {
                    Remove(&request->ios2_Req.io_Message.mn_Node);
                }
                replyRequest(unit, request, IOERR_ABORTED, 0);
            } else if (complete) {
                replyRequest(unit, request, request->ios2_Req.io_Error,
                    request->ios2_Req.io_Message.mn_Length >= sizeof(*request) ? request->ios2_WireError : 0);
            }
            Enable();
        }
        if (unit->hardware.online) {
            BOOL before = unit->hardware.link;

            BOOL maintenance = tick;
#ifdef __amigaos4__
            if (tick) {
                polls = (polls + 1) % POLLS_PER_SECOND;
                maintenance = polls == 0;
            }
#endif
            if (maintenance) {
                if (!virtioUpdateLink(&unit->hardware)) {
                    unit->failed = TRUE;
                }
                if (unit->hardware.tx_producer != unit->hardware.tx_consumer) {
                    if (++unit->transmit_age >= 10) {
                        unit->failed = TRUE;
                    }
                } else {
                    unit->transmit_age = 0;
                }
            }
            if (before != unit->hardware.link) {
                reportEvents(unit, unit->hardware.link ? S2EVENT_CONNECT : S2EVENT_DISCONNECT);
            }
            if (!unit->failed) {
                receivePackets(unit);
                transmitPackets(unit);
            }
            if (unit->failed) {
                virtioStop(&unit->hardware);
                reportEvents(unit, S2EVENT_OFFLINE | S2EVENT_ERROR | S2EVENT_HARDWARE);
                flushRequests(unit, NULL, FLUSH_DATA, S2ERR_OUTOFSERVICE, S2WERR_UNIT_OFFLINE);
            }
        }
        if (tick) {
            startTick(unit);
            tick_pending = TRUE;
        }
        ReleaseSemaphore(&unit->semaphore);
    }
done:
    if (tick_pending) {
        AbortIO(&unit->timer->tr_node);
        WaitIO(&unit->timer->tr_node);
    }
    if (!closeHardware(unit)) {
        // Keep the task, code and DMA mappings alive if the engine won't stop.
        unit->failed = TRUE;
        if (unit->caller) {
            Signal(unit->caller, unit->ready_signal);
        }
        for (;;) {
            Wait(SIGBREAKF_CTRL_C);
            if (unit->caller) {
                Signal(unit->caller, unit->ready_signal);
            }
        }
    }
#ifdef __amigaos4__
    if (unit->timer_iface) {
        DropInterface((struct Interface*)unit->timer_iface);
        unit->timer_iface = NULL;
    }
#endif
    if (unit->timer) {
        if (unit->timer->tr_node.io_Device) {
            CloseDevice(&unit->timer->tr_node);
        }
#ifdef __amigaos4__
        FreeSysObject(ASOT_IOREQUEST, unit->timer);
#else
        DeleteIORequest(&unit->timer->tr_node);
#endif
        unit->timer = NULL;
    }
    if (unit->queue) {
#ifdef __amigaos4__
        FreeSysObject(ASOT_PORT, unit->queue);
#else
        DeleteMsgPort(unit->queue);
#endif
        unit->queue = NULL;
    }
    if (unit->timer_port) {
#ifdef __amigaos4__
        FreeSysObject(ASOT_PORT, unit->timer_port);
#else
        DeleteMsgPort(unit->timer_port);
#endif
        unit->timer_port = NULL;
    }
    Forbid();
    unit->running = FALSE;
    if (unit->caller) {
        Signal(unit->caller, unit->ready_signal);
    }
    RemTask(NULL);
}
