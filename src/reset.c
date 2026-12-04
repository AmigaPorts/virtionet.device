/* SPDX-License-Identifier: MPL-2.0
 * A reboot does not reset PCI devices, so a controller left online would keep writing
 * received frames into memory the next system uses. ColdReboot() is hooked with
 * SetFunction() to stop every controller first. The module may live in ROM, so the stub
 * that carries the device base is generated in allocated memory.
 */
#include "device.h"
#include "transport.h"

#define __NOLIBBASE__
#include <proto/exec.h>

enum {
    LVO_COLD_REBOOT = -726,
    STUB_WORDS = 13,
};

static void haltControllers(struct VNetBase* base asm("a1"))
{
    struct ExecBase* SysBase = base->exec_base;

    // Interrupts stay off only across register writes; the reset follows.
    Disable();
    for (struct Node* node = base->units.lh_Head; node->ln_Succ; node = node->ln_Succ) {
        struct VNetUnit* unit = (void*)((UBYTE*)node - offsetof(struct VNetUnit, node));

        virtioHalt(&unit->hardware);
    }
    Enable();
}

static void putAddress(UWORD* words, const void* address)
{
    words[0] = (ULONG)address >> 16;
    words[1] = (ULONG)address;
}

BOOL installResetHook(struct VNetBase* base)
{
    struct ExecBase* SysBase = base->exec_base;
    UWORD* stub = AllocMem(STUB_WORDS * sizeof(UWORD), MEMF_PUBLIC);

    if (!stub) {
        return FALSE;
    }

    stub[0] = 0x48e7; // movem.l d0-d1/a0-a1,-(sp)
    stub[1] = 0xc0c0;
    stub[2] = 0x227c; // movea.l #base,a1
    putAddress(stub + 3, base);
    stub[5] = 0x4eb9; // jsr haltControllers
    putAddress(stub + 6, (const void*)haltControllers);
    stub[8] = 0x4cdf; // movem.l (sp)+,d0-d1/a0-a1
    stub[9] = 0x0303;
    stub[10] = 0x4ef9; // jmp previous ColdReboot

    // Nobody may run the stub before its jump target is filled in.
    Disable();
    base->old_cold_reboot = SetFunction((struct Library*)SysBase, LVO_COLD_REBOOT, (APTR)stub);
    putAddress(stub + 11, base->old_cold_reboot);
    CacheClearU();
    Enable();
    base->reset_stub = stub;
    return TRUE;
}

// Fails when someone has patched ColdReboot after us; the module must then stay loaded.
BOOL removeResetHook(struct VNetBase* base)
{
    struct ExecBase* SysBase = base->exec_base;

    if (!base->reset_stub) {
        return TRUE;
    }

    Disable();
    APTR current = SetFunction((struct Library*)SysBase, LVO_COLD_REBOOT, (APTR)base->old_cold_reboot);
    BOOL ours = current == (APTR)base->reset_stub;

    if (!ours) {
        SetFunction((struct Library*)SysBase, LVO_COLD_REBOOT, (APTR)current);
    }
    CacheClearU();
    Enable();
    if (!ours) {
        return FALSE;
    }

    FreeMem(base->reset_stub, STUB_WORDS * sizeof(UWORD));
    base->reset_stub = NULL;
    return TRUE;
}
