/* SPDX-License-Identifier: MPL-2.0 */
#include "device.h"

#include <exec/exec.h>
#include <interfaces/exec.h>

static const char id[] = VERSION_STRING;

static ULONG obtain(struct DeviceManagerInterface* self)
{
    return __atomic_fetch_add(&self->Data.RefCount, 1, __ATOMIC_RELAXED);
}

static ULONG release(struct DeviceManagerInterface* self)
{
    return __atomic_fetch_sub(&self->Data.RefCount, 1, __ATOMIC_RELAXED);
}

static void openUnit(struct DeviceManagerInterface* self, struct IORequest* io, ULONG number, ULONG flags)
{
    deviceOpen((struct IOSana2Req*)io, number, flags, (struct VNetBase*)self->Data.LibBase);
}

static APTR closeUnit(struct DeviceManagerInterface* self, struct IORequest* io)
{
    return (APTR)deviceClose((struct IOSana2Req*)io, (struct VNetBase*)self->Data.LibBase);
}

static APTR expunge(struct DeviceManagerInterface* self)
{
    return (APTR)deviceExpunge((struct VNetBase*)self->Data.LibBase);
}

static void beginRequest(struct DeviceManagerInterface* self, struct IORequest* io)
{
    beginIO((struct IOSana2Req*)io, (struct VNetBase*)self->Data.LibBase);
}

static void abortRequest(struct DeviceManagerInterface* self, struct IORequest* io)
{
    abortIO((struct IOSana2Req*)io, (struct VNetBase*)self->Data.LibBase);
}

static const APTR methods[] = {
    obtain, release, NULL, NULL, openUnit, closeUnit, expunge, NULL, beginRequest, abortRequest, (APTR)-1};

_Static_assert(sizeof(methods) - sizeof(APTR) ==
        sizeof(struct DeviceManagerInterface) - offsetof(struct DeviceManagerInterface, Obtain),
    "Device manager size");

static const struct TagItem manager[] = {
    {MIT_Name, (ULONG) "__device"}, {MIT_VectorTable, (ULONG)methods}, {MIT_Version, 1}, {TAG_DONE, 0}};

static const struct TagItem* const interfaces[] = {manager, NULL};

void dropInterfaces(struct VNetBase* base)
{
    struct ExecIFace* exec = base->exec;

    if (base->pci_base) {
        exec->DropInterface((struct Interface*)base->pci_base);
    }
    if (base->pci_library) {
        exec->CloseLibrary(base->pci_library);
    }
    if (base->utility) {
        exec->DropInterface((struct Interface*)base->utility);
    }
    if (base->utility_base) {
        exec->CloseLibrary(base->utility_base);
    }
}

static struct VNetBase* init(struct VNetBase* base, BPTR seglist, struct ExecIFace* exec)
{
    struct Library* library = &base->device.dd_Library;
    library->lib_Node.ln_Type = NT_DEVICE;
    library->lib_Node.ln_Name = (STRPTR)deviceName;
    library->lib_IdString = (STRPTR)id;
    library->lib_Version = LIBRARY_VERSION;
    library->lib_Revision = LIBRARY_REVISION;
    base->exec = exec;
    base->seglist = seglist;
    exec->InitSemaphore(&base->semaphore);
    initializeList(&base->units);

    base->pci_library = exec->OpenLibrary("pcie.library", 2);
    if (base->pci_library) {
        base->pci_base = (VNetPci*)exec->GetInterface(base->pci_library, "main", 1, NULL);
    }
    base->utility_base = exec->OpenLibrary("utility.library", 50);
    if (base->utility_base) {
        base->utility = (struct UtilityIFace*)exec->GetInterface(base->utility_base, "main", 1, NULL);
    }
    if (!base->pci_base || !base->utility || !installResetHook(base)) {
        dropInterfaces(base);
        return NULL;
    }

    registerUnits(base);
    return base;
}

static const struct TagItem deviceTags[] = {{CLT_DataSize, sizeof(struct VNetBase)}, {CLT_InitFunc, (ULONG)init},
    {CLT_Interfaces, (ULONG)interfaces}, {CLT_NoLegacyIFace, TRUE}, {TAG_DONE, 0}};

const struct Resident virtionetResident
    __attribute__((used)) = {RTC_MATCHWORD, (struct Resident*)&virtionetResident, (APTR)(&virtionetResident + 1),
        RTF_NATIVE | RTF_AUTOINIT, LIBRARY_VERSION, NT_DEVICE, 0, (STRPTR)deviceName, (STRPTR)id, (APTR)deviceTags};
