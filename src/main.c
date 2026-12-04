/* SPDX-License-Identifier: MPL-2.0 */
#include "device.h"

#include <exec/resident.h>
#include <exec/errors.h>
#include <utility/tagitem.h>

#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/pcie.h>

LONG __attribute__((used, section(".text.entry"))) doNotExecute(void)
{
    return -1;
}

const char deviceName[] = LIBRARY_NAME;
static const char deviceId[] = VERSION_STRING;
extern const UBYTE rom_end;
static APTR deviceInit(struct VNetBase* base asm("d0"), BPTR seglist asm("a0"), struct ExecBase* SysBase asm("a6"));
static BPTR deviceExpunge(struct VNetBase* base asm("a6"));

static LONG deviceOpen(struct IOSana2Req* request asm("a1"), ULONG number asm("d0"), ULONG flags asm("d1"),
    struct VNetBase* base asm("a6"))
{
    struct ExecBase* SysBase = base->exec_base;
    struct Library* UtilityBase = base->utility_base;
    BYTE error = IOERR_OPENFAIL;
    struct VNetUnit* unit = NULL;
    struct VNetOpener* opener = NULL;

    ObtainSemaphore(&base->semaphore);
    if (request->ios2_Req.io_Message.mn_Length < sizeof(struct IOStdReq) || flags & ~(SANA2OPF_MINE | SANA2OPF_PROM) ||
        ((flags & SANA2OPF_PROM) && !(flags & SANA2OPF_MINE))) {
        goto done;
    }
    for (struct Node* node = base->units.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct VNetUnit* candidate = (void*)((UBYTE*)node - offsetof(struct VNetUnit, node));

        if (candidate->number == number) {
            unit = candidate;
            break;
        }
    }
    // A running unit that failed stays unusable until its openers close; a stopped one restarts.
    if (!unit || (unit->running && unit->failed)) {
        goto done;
    }
    if (unit->unit.unit_OpenCnt && (unit->exclusive || (flags & SANA2OPF_MINE))) {
        error = IOERR_UNITBUSY;
        goto done;
    }
    if (request->ios2_Req.io_Message.mn_Length >= sizeof(*request)) {
        struct TagItem* tags = request->ios2_BufferManagement;
        opener = AllocMem(sizeof(*opener), MEMF_PUBLIC | MEMF_CLEAR);
        if (!opener) {
            goto done;
        }
        opener->receive = (BufferCopy)GetTagData(S2_CopyToBuff, 0, tags);
        opener->transmit = (BufferCopy)GetTagData(S2_CopyFromBuff, 0, tags);
        opener->filter = (struct Hook*)GetTagData(S2_PacketFilter, 0, tags);
        opener->flags = flags;
        initializeList(&opener->types);
        initializeList(&opener->multicast);
        if ((!opener->receive) != (!opener->transmit)) {
            goto done;
        }
    }
    if (!unit->running) {
        BYTE signal = AllocSignal(-1);

        if (signal < 0) {
            goto done;
        }
        unit->ready_signal = 1UL << signal;
        unit->caller = FindTask(NULL);
        SetSignal(0, unit->ready_signal);
        unit->task.tc_UserData = unit;
        unit->task.tc_Node.ln_Type = NT_TASK;
        unit->task.tc_Node.ln_Name = (char*)deviceName;
        unit->task.tc_Node.ln_Pri = 5;
        unit->task.tc_SPLower = unit->stack;
        unit->task.tc_SPUpper = unit->stack + sizeof(unit->stack);
        unit->task.tc_SPReg = unit->task.tc_SPUpper;
        initializeList(&unit->task.tc_MemEntry);
        unit->ready = FALSE;
        unit->quit = FALSE;
        unit->failed = FALSE;
        unit->configured = FALSE;
        unit->running = TRUE;
        AddTask(&unit->task, (APTR)unitTask, NULL);
        Wait(unit->ready_signal);
        FreeSignal(signal);
        unit->caller = NULL;
        if (!unit->ready) {
            goto done;
        }
    }
    ObtainSemaphore(&unit->semaphore);
    if (opener) {
        AddTail(&unit->openers, &opener->node);
        request->ios2_BufferManagement = opener;
    }
    unit->exclusive = !!(flags & SANA2OPF_MINE);
    ++unit->unit.unit_OpenCnt;
    ++base->device.dd_Library.lib_OpenCnt;
    base->device.dd_Library.lib_Flags &= ~LIBF_DELEXP;
    request->ios2_Req.io_Unit = &unit->unit;
    error = 0;
    ReleaseSemaphore(&unit->semaphore);
done:
    if (error) {
        if (opener) {
            FreeMem(opener, sizeof(*opener));
        }
        request->ios2_Req.io_Device = (void*)-1;
        request->ios2_Req.io_Unit = (void*)-1;
    }
    request->ios2_Req.io_Error = error;
    ReleaseSemaphore(&base->semaphore);
    return error;
}

// Stop an idle unit's task, resetting the device and freeing its DMA memory.
static void stopUnit(struct VNetUnit* unit)
{
    struct ExecBase* SysBase = unit->base->exec_base;

    if (!unit->running) {
        return;
    }
    // SIGF_SINGLE needs no allocation, so the last close cannot leave a stale unit running.
    unit->caller = FindTask(NULL);
    unit->ready_signal = SIGF_SINGLE;
    SetSignal(0, SIGF_SINGLE);
    unit->quit = TRUE;
    Signal(&unit->task, SIGBREAKF_CTRL_C);
    // Signalled once the task has gone, or if its controller would not stop.
    Wait(SIGF_SINGLE);
    unit->caller = NULL;
}

static BPTR deviceClose(struct IOSana2Req* request asm("a1"), struct VNetBase* base asm("a6"))
{
    struct ExecBase* SysBase = base->exec_base;
    struct VNetUnit* unit = (void*)request->ios2_Req.io_Unit;

    ObtainSemaphore(&base->semaphore);
    ObtainSemaphore(&unit->semaphore);
    if (request->ios2_Req.io_Message.mn_Length >= sizeof(*request)) {
        struct VNetOpener* opener = request->ios2_BufferManagement;

        flushRequests(unit, opener, FLUSH_ALL, IOERR_ABORTED, 0);
        Remove(&opener->node);
        struct Node* node;

        while ((node = RemHead(&opener->types))) {
            FreeMem(node, sizeof(struct VNetType));
        }
        while ((node = RemHead(&opener->multicast))) {
            FreeMem(node, sizeof(struct VNetMulticast));
        }
        FreeMem(opener, sizeof(*opener));
        request->ios2_BufferManagement = NULL;
    }
    --unit->unit.unit_OpenCnt;
    --base->device.dd_Library.lib_OpenCnt;
    if (!unit->unit.unit_OpenCnt) {
        unit->exclusive = FALSE;
    }
    request->ios2_Req.io_Device = (void*)-1;
    request->ios2_Req.io_Unit = (void*)-1;
    ReleaseSemaphore(&unit->semaphore);
    if (!unit->unit.unit_OpenCnt) {
        stopUnit(unit);
    }
    BOOL expunge = base->device.dd_Library.lib_Flags & LIBF_DELEXP;

    ReleaseSemaphore(&base->semaphore);
    return expunge ? deviceExpunge(base) : 0;
}

static BPTR deviceExpunge(struct VNetBase* base asm("a6"))
{
    struct ExecBase* SysBase = base->exec_base;

    // Exec may call Expunge under Forbid from a low-memory handler, so never wait here.
    base->device.dd_Library.lib_Flags |= LIBF_DELEXP;
    if (base->device.dd_Library.lib_OpenCnt || !AttemptSemaphore(&base->semaphore)) {
        return 0;
    }
    for (struct Node* node = base->units.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct VNetUnit* unit = (void*)((UBYTE*)node - offsetof(struct VNetUnit, node));

        // Unit tasks stop when their last opener closes; one still running has a wedged device.
        if (unit->running || unit->allocation || unit->hardware.device) {
            ReleaseSemaphore(&base->semaphore);
            return 0;
        }
    }
    if (!removeResetHook(base)) {
        ReleaseSemaphore(&base->semaphore);
        return 0;
    }
    struct Node* node;

    while ((node = RemHead(&base->units))) {
        FreeMem((UBYTE*)node - offsetof(struct VNetUnit, node), sizeof(struct VNetUnit));
    }
    BPTR seglist = base->seglist;

    CloseLibrary(base->pci_base);
    CloseLibrary(base->utility_base);
    Remove(&base->device.dd_Library.lib_Node);
    ULONG negative = base->device.dd_Library.lib_NegSize;

    ReleaseSemaphore(&base->semaphore);
    FreeMem((UBYTE*)base - negative, negative + base->device.dd_Library.lib_PosSize);
    return seglist;
}

static ULONG reserved(void)
{
    return 0;
}

static const APTR vectors[] = {
    (APTR)deviceOpen,
    (APTR)deviceClose,
    (APTR)deviceExpunge,
    (APTR)reserved,
    (APTR)beginIO,
    (APTR)abortIO,
    (APTR)-1,
};

static const ULONG initTable[] = {sizeof(struct VNetBase), (ULONG)vectors, 0, (ULONG)deviceInit};

const struct Resident virtionetResident __attribute__((used, aligned(2))) = {
    RTC_MATCHWORD,
    (struct Resident*)&virtionetResident,
    (APTR)&rom_end,
    RTF_AUTOINIT,
    LIBRARY_VERSION,
    NT_DEVICE,
    0,
    (APTR)deviceName,
    (APTR)deviceId,
    (APTR)initTable,
};

static APTR deviceInit(struct VNetBase* base asm("d0"), BPTR seglist asm("a0"), struct ExecBase* SysBase asm("a6"))
{
    base->exec_base = SysBase;
    base->seglist = seglist;
    InitSemaphore(&base->semaphore);
    initializeList(&base->units);
    struct Library* PCIEBase = OpenLibrary("pcie.library", 2);

    base->pci_base = PCIEBase;
    base->utility_base = OpenLibrary("utility.library", 36);
    if (!PCIEBase || !base->utility_base) {
        goto fail;
    }
    base->device.dd_Library.lib_Node.ln_Name = (char*)deviceName;
    base->device.dd_Library.lib_Node.ln_Type = NT_DEVICE;
    base->device.dd_Library.lib_Version = LIBRARY_VERSION;
    base->device.dd_Library.lib_Revision = LIBRARY_REVISION;
    base->device.dd_Library.lib_IdString = (STRPTR)deviceId;
    base->device.dd_Library.lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    if (!installResetHook(base)) {
        goto fail;
    }
    static const UWORD identifiers[] = {VIRTIO_NET_MODERN, VIRTIO_NET_TRANSITIONAL};
    ULONG number = 0;

    for (unsigned id = 0; id < sizeof(identifiers) / sizeof(*identifiers); ++id) {
        struct pci_dev* board = NULL;

        while ((board = pci_find_device(VIRTIO_VENDOR, identifiers[id], board))) {
            if (!isVirtioNet(PCIEBase, board)) {
                continue;
            }
            struct VNetUnit* unit = AllocMem(sizeof(*unit), MEMF_PUBLIC | MEMF_CLEAR);

            if (!unit) {
                return base;
            }
            unit->base = base;
            unit->board = board;
            unit->number = number++;
            unit->irq_signal = -1;
            InitSemaphore(&unit->semaphore);
            initializeList(&unit->openers);
            initializeList(&unit->reads);
            initializeList(&unit->writes);
            initializeList(&unit->events);
            initializeList(&unit->orphans);
            AddTail(&base->units, &unit->node);
        }
    }
    return base;
fail:
    if (PCIEBase) {
        CloseLibrary(PCIEBase);
    }
    if (base->utility_base) {
        CloseLibrary(base->utility_base);
    }
    ULONG negative = base->device.dd_Library.lib_NegSize;

    FreeMem((UBYTE*)base - negative, negative + base->device.dd_Library.lib_PosSize);
    return NULL;
}
