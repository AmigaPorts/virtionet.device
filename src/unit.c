/* SPDX-License-Identifier: MPL-2.0 */
#include "device.h"

#include <exec/errors.h>

#define __NOLIBBASE__
#include <proto/exec.h>

void replyRequest(struct VNetUnit* unit, struct IOSana2Req* request, BYTE error, ULONG wire)
{
    struct ExecBase* SysBase = unit->base->exec_base;

    request->ios2_Req.io_Error = error;
    if (request->ios2_Req.io_Message.mn_Length >= sizeof(*request)) {
        request->ios2_WireError = wire;
    }
    ReplyMsg(&request->ios2_Req.io_Message);
}

void flushRequests(struct VNetUnit* unit, struct VNetOpener* opener, ULONG which, BYTE error, ULONG wire)
{
    struct ExecBase* SysBase = unit->base->exec_base;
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

static void startTick(struct VNetUnit* unit)
{
    struct ExecBase* SysBase = unit->base->exec_base;

    unit->timer->tr_node.io_Command = TR_ADDREQUEST;
    unit->timer->tr_time.tv_secs = 1;
    unit->timer->tr_time.tv_micro = 0;
    SendIO(&unit->timer->tr_node);
}

void unitTask(void)
{
    struct ExecBase* SysBase = *(struct ExecBase**)4;
    struct VNetUnit* unit = FindTask(NULL)->tc_UserData;
    BOOL tick_pending = FALSE;

    unit->queue = CreateMsgPort();
    unit->timer_port = CreateMsgPort();
    if (!unit->queue || !unit->timer_port) {
        goto done;
    }
    unit->timer = (void*)CreateIORequest(unit->timer_port, sizeof(*unit->timer));
    if (!unit->timer) {
        goto done;
    }
    if (OpenDevice(TIMERNAME, UNIT_MICROHZ, &unit->timer->tr_node, 0)) {
        unit->timer->tr_node.io_Device = NULL;
        goto done;
    }
    // A setup failure is not latched: the task exits and the next OpenDevice retries.
    if (!openHardware(unit)) {
        goto done;
    }
    unit->ready = TRUE;
    Signal(unit->caller, unit->ready_signal);
    startTick(unit);
    tick_pending = TRUE;
    while (!unit->quit) {
        Wait((1UL << unit->queue->mp_SigBit) | (1UL << unit->irq_signal) | (1UL << unit->timer_port->mp_SigBit) |
            SIGBREAKF_CTRL_C);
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

            if (tick) {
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
    if (unit->timer) {
        if (unit->timer->tr_node.io_Device) {
            CloseDevice(&unit->timer->tr_node);
        }
        DeleteIORequest(&unit->timer->tr_node);
        unit->timer = NULL;
    }
    if (unit->queue) {
        DeleteMsgPort(unit->queue);
        unit->queue = NULL;
    }
    if (unit->timer_port) {
        DeleteMsgPort(unit->timer_port);
        unit->timer_port = NULL;
    }
    Forbid();
    unit->running = FALSE;
    if (unit->caller) {
        Signal(unit->caller, unit->ready_signal);
    }
    RemTask(NULL);
}
