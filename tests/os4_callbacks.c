// SPDX-License-Identifier: MPL-2.0
// Compile with the AmigaOS 4 SDK and link with src/os4/callbacks.c.
#include "device.h"
#include <interfaces/exec.h>
#include <interfaces/utility.h>
#include <exec/errors.h>
#include <exec/emulation.h>

const char deviceName[] = "virtionet.device";
static struct VNetBase base;
static struct VNetUnit unit;
static struct VNetOpener opener;
static struct IOSana2Req request;
static struct Sana2Hook hook;
static unsigned halts, calls, legacy;
static APTR to, from;
static ULONG action;

void virtioHalt(struct VirtioHardware* hw)
{
    if (hw == &unit.hardware) {
        ++halts;
    }
}

static ULONG APICALL callHook(struct UtilityIFace* self, struct Hook* h, APTR object, APTR message)
{
    struct SANA2CopyHookMsg* copy = message;
    if (self != base.utility || h != &hook.s2h_Hook || object != &request || copy->schm_MsgSize != sizeof(*copy) ||
        copy->schm_To != to || copy->schm_From != from || copy->schm_Method != action ||
        copy->schm_Size != request.ios2_DataLength) {
        return FALSE;
    }
    ++calls;
    return TRUE;
}

static ULONG APICALL oldCopy(struct ExecIFace* self, CONST_APTR routine, const struct TagItem* tags)
{
    if (self != base.exec || routine != (action == S2_CopyToBuff ? opener.receive : opener.transmit) ||
        tags[0].ti_Tag != ET_RegisterA0 || tags[0].ti_Data != (ULONG)to || tags[1].ti_Tag != ET_RegisterA1 ||
        tags[1].ti_Data != (ULONG)from || tags[2].ti_Tag != ET_RegisterD0 ||
        tags[2].ti_Data != request.ios2_DataLength || tags[3].ti_Tag != TAG_DONE) {
        return FALSE;
    }
    ++legacy;
    return TRUE;
}

static BOOL APICALL onReset(struct ExecIFace* self, struct Interrupt* reset)
{
    if (self != base.exec || reset->is_Data != &base) {
        return FALSE;
    }
    reset->is_Code(NULL, NULL, reset->is_Data);
    return TRUE;
}

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c))                                                                                                      \
            return __LINE__;                                                                                           \
    } while (0)
int main(void)
{
    static struct ExecIFace exec = {.Emulate = oldCopy, .AddResetCallback = onReset};
    static struct UtilityIFace utility = {.CallHookPkt = callHook};
    Tag methods[] = {S2_CopyToBuff, TAG_END, TAG_END};

    base.exec = &exec;
    base.utility = &utility;
    unit.base = &base;
    initializeList(&base.units);
    base.units.lh_Head = &unit.node;
    unit.node.ln_Succ = (APTR)&base.units.lh_Tail;
    CHECK(installResetHook(&base) && halts == 1);

    opener.receive = &base;
    opener.transmit = &unit;
    request.ios2_BufferManagement = &opener;
    to = &unit;
    from = &base;
    request.ios2_DataLength = 1456;
    action = S2_CopyToBuff;
    CHECK(copyPacket(&unit, &request, action, to, from));
    action = S2_CopyFromBuff;
    CHECK(copyPacket(&unit, &request, action, to, from) && legacy == 2);
    hook.s2h_Methods = methods;
    hook.s2h_Hook.h_Entry = (APTR)callHook;
    request.ios2_Data = &hook;
    request.ios2_DataLength = sizeof(hook) - 1;
    CHECK(installCopyHook(&opener, &request) && request.ios2_Req.io_Error == IOERR_BADLENGTH);
    request.ios2_DataLength++;
    CHECK(installCopyHook(&opener, &request) && request.ios2_WireError == S2WERR_FUNCTIONS_MISSING);
    CHECK(!opener.copy_hook);
    methods[1] = S2_CopyFromBuff;
    request.ios2_Req.io_Error = 0;
    CHECK(installCopyHook(&opener, &request) && opener.copy_hook == &hook.s2h_Hook && !request.ios2_Req.io_Error);
    CHECK(installCopyHook(&opener, &request) && request.ios2_Req.io_Error == IOERR_UNITBUSY);
    request.ios2_DataLength = 64;
    CHECK(copyPacket(&unit, &request, action, to, from));
    action = S2_CopyToBuff;
    CHECK(copyPacket(&unit, &request, action, to, from) && calls == 2 && legacy == 2);
    opener.copy_hook = NULL;
    opener.io_started = TRUE;
    CHECK(installCopyHook(&opener, &request) && request.ios2_Req.io_Error == IOERR_UNITBUSY && !opener.copy_hook);
    return 0;
}
