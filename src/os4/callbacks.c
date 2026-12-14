/* SPDX-License-Identifier: MPL-2.0 */
#include "device.h"

#include <exec/emulation.h>
#include <exec/errors.h>
#include <interfaces/exec.h>
#include <interfaces/utility.h>

static ULONG haltControllers(struct ExceptionContext* context, struct ExecBase* sys, APTR data)
{
    (void)context;
    (void)sys;
    struct VNetBase* base = data;

    for (struct Node* node = base->units.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct VNetUnit* unit = (void*)((UBYTE*)node - offsetof(struct VNetUnit, node));

        virtioHalt(&unit->hardware);
    }

    return 0;
}

BOOL installResetHook(struct VNetBase* base)
{
    base->reset.is_Node.ln_Type = NT_INTERRUPT;
    base->reset.is_Node.ln_Name = (STRPTR)deviceName;
    base->reset.is_Data = base;
    base->reset.is_Code = (APTR)haltControllers;
    return base->exec->AddResetCallback(&base->reset);
}

BOOL removeResetHook(struct VNetBase* base)
{
    base->exec->RemResetCallback(&base->reset);
    return TRUE;
}

BOOL installCopyHook(struct VNetOpener* opener, struct IOSana2Req* request)
{
    struct Sana2Hook* hook = request->ios2_Data;

    if (request->ios2_DataLength < sizeof(*hook)) {
        request->ios2_Req.io_Error = IOERR_BADLENGTH;
    } else if (opener->io_started || opener->copy_hook) {
        request->ios2_Req.io_Error = IOERR_UNITBUSY;
    } else {
        BOOL receive = FALSE;
        BOOL transmit = FALSE;

        if (hook && hook->s2h_Hook.h_Entry && hook->s2h_Methods) {
            for (const Tag* method = hook->s2h_Methods; *method != TAG_END; ++method) {
                receive |= *method == S2_CopyToBuff;
                transmit |= *method == S2_CopyFromBuff;
            }
        }

        if (receive && transmit) {
            opener->copy_hook = &hook->s2h_Hook;
        } else {
            request->ios2_Req.io_Error = S2ERR_BAD_ARGUMENT;
            request->ios2_WireError = S2WERR_FUNCTIONS_MISSING;
        }
    }

    return TRUE;
}

BOOL copyPacket(struct VNetUnit* unit, struct IOSana2Req* request, ULONG method, APTR to, APTR from)
{
    struct VNetOpener* opener = request->ios2_BufferManagement;

    if (opener->copy_hook) {
        struct SANA2CopyHookMsg message = {method, sizeof(message), to, from, request->ios2_DataLength};

        return unit->base->utility->CallHookPkt(opener->copy_hook, request, &message);
    }

    // OpenDevice's original SANA-II callbacks use the Amiga register ABI.
    const struct TagItem tags[] = {{ET_RegisterA0, (ULONG)to}, {ET_RegisterA1, (ULONG)from},
        {ET_RegisterD0, request->ios2_DataLength}, {TAG_DONE, 0}};
    BufferCopy callback = method == S2_CopyToBuff ? opener->receive : opener->transmit;

    return unit->base->exec->Emulate(callback, tags);
}
