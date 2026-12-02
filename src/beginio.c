/* SPDX-License-Identifier: MPL-2.0 */
#include "device.h"

#include <exec/errors.h>

#define __NOLIBBASE__
#include <proto/exec.h>

void beginIO(struct IOSana2Req* request asm("a1"), struct VNetBase* base asm("a6"))
{
    struct ExecBase* SysBase = base->exec_base;
    struct VNetUnit* unit = (void*)request->ios2_Req.io_Unit;

    request->ios2_Req.io_Error = 0;
    request->ios2_Req.io_Flags &= ~IOF_QUICK;
    PutMsg(unit->queue, &request->ios2_Req.io_Message);
}

LONG abortIO(struct IOSana2Req* request asm("a1"), struct VNetBase* base asm("a6"))
{
    struct ExecBase* SysBase = base->exec_base;
    struct VNetUnit* unit = (void*)request->ios2_Req.io_Unit;
    LONG result = IOERR_NOCMD;

    Disable();
    if (unit->active == request) {
        unit->aborted = TRUE;
        result = 0;
    } else {
        struct List* lists[] = {&unit->queue->mp_MsgList, &unit->reads, &unit->writes, &unit->events, &unit->orphans};

        for (unsigned i = 0; i < sizeof(lists) / sizeof(*lists); ++i) {
            for (struct Node* node = lists[i]->lh_Head; node->ln_Succ; node = node->ln_Succ) {
                if (node == &request->ios2_Req.io_Message.mn_Node) {
                    Remove(node);
                    replyRequest(unit, request, IOERR_ABORTED, 0);
                    result = 0;
                    break;
                }
            }
            if (!result) {
                break;
            }
        }
        if (result) {
            for (unsigned i = 0; i < VIRTIO_RING_COUNT; ++i) {
                if (unit->transmit[i] != request) {
                    continue;
                }
                // Hardware owns a private packet copy, never the caller's data.
                unit->transmit[i] = NULL;
                replyRequest(unit, request, IOERR_ABORTED, 0);
                result = 0;
                break;
            }
        }
    }
    Enable();
    return result;
}
