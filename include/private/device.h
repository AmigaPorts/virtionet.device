/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/execbase.h>
#include <exec/devices.h>
#include <exec/memory.h>
#include <exec/semaphores.h>
#include <exec/interrupts.h>
#include <devices/sana2.h>
#include <devices/timer.h>
#include <utility/hooks.h>
#include <dos/dos.h>
#include <stddef.h>
#include <libraries/openpci.h>
#include "transport.h"

struct VNetBase;

#ifdef __amigaos4__
#define VNET_EXEC(base_ptr) struct ExecIFace* IExec = (base_ptr)->exec
#define VNET_UTILITY(base_ptr) struct UtilityIFace* IUtility = (base_ptr)->utility
#define VNET_REG(name)
#define VNET_LOCAL
#define VNET_ALLOC(size) AllocVecTags((size), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE)
#define VNET_FREE(ptr, size) FreeVec((ptr))
typedef APTR BufferCopy;
#else
#define VNET_EXEC(base_ptr) struct ExecBase* SysBase = (base_ptr)->exec_base
#define VNET_UTILITY(base_ptr) struct Library* UtilityBase = (base_ptr)->utility_base
#define VNET_REG(name) asm(name)
#define VNET_LOCAL static
#define VNET_ALLOC(size) AllocMem((size), MEMF_PUBLIC | MEMF_CLEAR)
#define VNET_FREE(ptr, size) FreeMem((ptr), (size))
typedef BOOL (*BufferCopy)(APTR destination asm("a0"), APTR source asm("a1"), ULONG length asm("d0"));
#endif

struct VNetOpener {
    struct Node node;
#ifdef __amigaos4__
    struct Hook* copy_hook;
    BOOL io_started;
#endif
    BufferCopy receive, transmit;
    struct Hook* filter;
    ULONG flags;
    struct List types, multicast;
};

struct VNetType {
    struct Node node;
    ULONG type;
    struct Sana2PacketTypeStats stats;
};

struct VNetMulticast {
    struct Node node;
    UBYTE first[6], last[6];
    ULONG references;
};

struct VNetUnit {
    struct Unit unit;
    struct Node node;
    struct VNetBase* base;
    struct pci_dev* board;
    struct VirtioHardware hardware;
#ifdef __amigaos4__
    struct Task* worker;
#else
    struct Task task;
    UBYTE stack[16384];
#endif
    struct SignalSemaphore semaphore;
    struct Task* caller;
    ULONG ready_signal, number;
    struct MsgPort* queue;
    struct MsgPort* timer_port;
    struct timerequest* timer;
#ifdef __amigaos4__
    struct TimerIFace* timer_iface;
#endif
    struct Interrupt interrupt;
    BYTE irq_signal;
    UWORD saved_command;
    UBYTE* allocation;
    BOOL ready, running, vectors, server, configured, exclusive, quit, failed;
    UBYTE address[6];
    struct List openers, reads, writes, events, orphans;
    struct IOSana2Req* active;
    BOOL aborted;
    struct IOSana2Req* transmit[VIRTIO_RING_COUNT];
    ULONG transmit_age;
    struct Sana2DeviceStats stats;
};

struct VNetBase {
    struct Device device;
    struct ExecBase* exec_base;
    VNetPci* pci_base;
#ifdef __amigaos4__
    struct ExecIFace* exec;
    struct UtilityIFace* utility;
    struct Library* pci_library;
    struct Interrupt reset;
#endif
    struct Library* utility_base;
    BPTR seglist;
    struct SignalSemaphore semaphore;
    struct List units;
#ifndef __amigaos4__
    UWORD* reset_stub;
    APTR old_cold_reboot;
#endif
};

static inline struct Task* unitWorker(struct VNetUnit* unit)
{
#ifdef __amigaos4__
    return unit->worker;
#else
    return &unit->task;
#endif
}

extern const char deviceName[];
BOOL installResetHook(struct VNetBase* base);
BOOL removeResetHook(struct VNetBase* base);
#ifdef __amigaos4__
void registerUnits(struct VNetBase* base);
void unitTask(struct VNetUnit* unit);
LONG deviceOpen(struct IOSana2Req* request, ULONG number, ULONG flags, struct VNetBase* base);
BPTR deviceClose(struct IOSana2Req* request, struct VNetBase* base);
BPTR deviceExpunge(struct VNetBase* base);
void dropInterfaces(struct VNetBase* base);
BOOL installCopyHook(struct VNetOpener* opener, struct IOSana2Req* request);
BOOL copyPacket(struct VNetUnit* unit, struct IOSana2Req* request, ULONG method, APTR to, APTR from);
#else
void unitTask(void);
#endif
BOOL openHardware(struct VNetUnit* unit);
BOOL closeHardware(struct VNetUnit* unit);
BOOL performIO(struct VNetUnit* unit, struct IOSana2Req* request);
void receivePackets(struct VNetUnit* unit);
void transmitPackets(struct VNetUnit* unit);
void reportEvents(struct VNetUnit* unit, ULONG events);
enum {
    FLUSH_DATA = 1,   // pending reads, orphan reads, writes and in-flight transmits
    FLUSH_EVENTS = 2, // pending S2_ONEVENT requests
    FLUSH_QUEUED = 4, // requests not yet taken from the unit's message port
    FLUSH_ALL = FLUSH_DATA | FLUSH_EVENTS | FLUSH_QUEUED
};

void flushRequests(struct VNetUnit* unit, struct VNetOpener* opener, ULONG which, BYTE error, ULONG wire);
void beginIO(struct IOSana2Req* request VNET_REG("a1"), struct VNetBase* base VNET_REG("a6"));
LONG abortIO(struct IOSana2Req* request VNET_REG("a1"), struct VNetBase* base VNET_REG("a6"));
void replyRequest(struct VNetUnit* unit, struct IOSana2Req* request, BYTE error, ULONG wire);
static inline void initializeList(struct List* list)
{
    list->lh_Head = (void*)&list->lh_Tail;
    list->lh_Tail = NULL;
    list->lh_TailPred = (void*)&list->lh_Head;
}

static inline void copyBytes(void* destination, const void* source, unsigned length)
{
    UBYTE* out = destination;
    const UBYTE* in = source;

    while (length--) {
        *out++ = *in++;
    }
}
