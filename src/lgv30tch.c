/*
 * lgv30tch.c - LG V30 (joan) STM FTM4 touch bring-up driver
 *
 * KMDF function driver for ACPI\STFT0400 (LG V30 touch, FTM4 / FTS protocol).
 * v1 goal: prove I2C reachability, run FTS init, poll events, expose state
 * through IOCTLs. No HID reporting yet.
 */

#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000008
#endif
#define RESHUB_USE_HELPER_ROUTINES 1

#include <ntddk.h>
#include <wdf.h>
#include <spb.h>
#include <reshub.h>
#include <gpio.h>
#include <vhf.h>

/* GPIO client IOCTL codes (gpio.h values, re-stated so a header mismatch
 * cannot silently change them) */
#ifndef IOCTL_GPIO_READ_PINS
#define IOCTL_GPIO_READ_PINS  CTL_CODE(0x0000003F, 0x0, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif
#ifndef IOCTL_GPIO_WRITE_PINS
#define IOCTL_GPIO_WRITE_PINS CTL_CODE(0x0000003F, 0x1, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif

#define TCH_TAG        'hctL'
#define TCH_MAX_SLOTS  10
#define TCH_EVENT_SIZE 8

#define IOCTL_TCH_GET_STATE  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TCH_REINIT     CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TCH_XFER       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_TCH_BIGREAD    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _TCH_SLOT {
    UCHAR  Active;
    UCHAR  TouchId;
    USHORT X;
    USHORT Y;
    UCHAR  Z;
    UCHAR  W;
    UCHAR  H;
    UCHAR  Orient;
} TCH_SLOT;

typedef struct _TCH_STATE {
    UCHAR  Inited;        /* 1 = FTS controller ready and sensing */
    UCHAR  Step;          /* last init step reached, for diagnosis */
    UCHAR  Reserved0[2];
    ULONG  Inits;
    ULONG  IoErrors;
    ULONG  ReadyRetries;
    ULONG  EventCount;
    UCHAR  Raw[32];       /* first raw event bytes seen, for diagnosis */
    ULONG  RawLen;
    TCH_SLOT Slots[TCH_MAX_SLOTS];
} TCH_STATE;

typedef struct _TCH_XFER_IN {
    UCHAR  Cmd[8];
    ULONG  CmdLen;
    ULONG  ReadLen;
} TCH_XFER_IN;

typedef struct _TCH_XFER_OUT {
    NTSTATUS Status;
    ULONG    Bytes;
    UCHAR    Data[64];
} TCH_XFER_OUT;

typedef TCH_SLOT      *PTCH_SLOT;
typedef TCH_STATE     *PTCH_STATE;
typedef TCH_XFER_IN   *PTCH_XFER_IN;
typedef TCH_XFER_OUT  *PTCH_XFER_OUT;

typedef struct _DEV_CTX {
    WDFDEVICE     Device;
    WDFIOTARGET   Spb;
    LARGE_INTEGER PeripheralId;
    BOOLEAN       ConnectionFound;
    BOOLEAN       SpbOpen;
    BOOLEAN       Powered;
    ULONG         BusProbe;
    LARGE_INTEGER GpioId[4];
    ULONG         GpioCount;
    UCHAR         Dbg[64];
    WDFINTERRUPT  Irq;
    volatile LONG IrqCount;
    BOOLEAN       IrqOk;
    WDFTIMER      Timer;
    WDFWAITLOCK   Lock;
    ULONG         IdleTicks;
    TCH_STATE     State;
    /* HID (VHF) side */
    VHFHANDLE     Vhf;
    BOOLEAN       VhfStarted;
    UCHAR         VhfErr;
    UCHAR         VhfErr2;
    PETHREAD      Thread;
    volatile LONG ThreadStop;
    ULONG         LastSig;
    ULONG         ScanTicks;
} DEV_CTX, *PDEV_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEV_CTX, TchGetCtx)

/* KMDF entry stub references the GS cookie even with /GS- */
void __security_init_cookie(void)
{
}

/* prebuilt static libs (vhfkm, libcntpr, ntoskrnl gshandler) reference this;
 * the WDK does not ship BufferOverflowK for arm64 in this package, and our own
 * code is /GS-, so a stub keeps the prebuilt objects linkable */
void __security_check_cookie(ULONG_PTR cookie)
{
    UNREFERENCED_PARAMETER(cookie);
}


static VOID TchSleep(ULONG ms)
{
    LARGE_INTEGER d;
    d.QuadPart = -((LONGLONG)ms * 10000);
    KeDelayExecutionThread(KernelMode, FALSE, &d);
}

/* ---------------- SPB helpers ---------------- */

static NTSTATUS TchSpbWrite(PDEV_CTX ctx, PVOID buf, ULONG len)
{
    WDF_MEMORY_DESCRIPTOR  mem;
    WDF_REQUEST_SEND_OPTIONS opts;
    ULONG_PTR written = 0;
    NTSTATUS status;

    if (ctx->Spb == WDF_NO_HANDLE || buf == NULL || len == 0 || len > MAXULONG) {
        return STATUS_INVALID_PARAMETER;
    }

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&mem, buf, len);
    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_MS(500));

    status = WdfIoTargetSendWriteSynchronously(ctx->Spb, NULL, &mem, NULL, &opts, &written);
    if (NT_SUCCESS(status) && written != len) {
        status = STATUS_DEVICE_DATA_ERROR;
    }
    return status;
}

static NTSTATUS TchSpbRead(PDEV_CTX ctx, PVOID cmd, ULONG cmdLen, PVOID out, ULONG outLen)
{
    SPB_TRANSFER_LIST_AND_ENTRIES(2) seq;
    WDF_MEMORY_DESCRIPTOR  seqDesc;
    WDF_OBJECT_ATTRIBUTES  attrs;
    WDF_REQUEST_SEND_OPTIONS opts;
    WDFREQUEST request = WDF_NO_HANDLE;
    ULONG_PTR transferred = 0;
    NTSTATUS status;

    if (ctx->Spb == WDF_NO_HANDLE || cmd == NULL || out == NULL ||
        cmdLen == 0 || outLen == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    status = WdfRequestCreate(&attrs, ctx->Spb, &request);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    SPB_TRANSFER_LIST_INIT(&seq.List, 2);
    seq.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionToDevice, 0, cmd, cmdLen);
    seq.ExtraTransfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionFromDevice, 0, out, outLen);

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&seqDesc, &seq, sizeof(seq));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opts, WDF_REL_TIMEOUT_IN_MS(500));

    status = WdfIoTargetSendIoctlSynchronously(
        ctx->Spb, request, IOCTL_SPB_EXECUTE_SEQUENCE,
        &seqDesc, NULL, &opts, &transferred);

    WdfObjectDelete(request);

    if (NT_SUCCESS(status) && transferred != (cmdLen + outLen)) {
        status = STATUS_DEVICE_DATA_ERROR;
    }
    return status;
}

/* ---------------- FTS protocol ---------------- */

static VOID TchClearSlots(PDEV_CTX ctx)
{
    RtlZeroMemory(ctx->State.Slots, sizeof(ctx->State.Slots));
}

static VOID TchParseEvent(PDEV_CTX ctx, PUCHAR ev)
{
    UCHAR  id  = (UCHAR)(ev[0] & 0x0F);
    UCHAR  tid = (UCHAR)((ev[0] >> 4) & 0x0F);
    USHORT x, y;
    TCH_SLOT *slot;

    ctx->State.EventCount++;

    if (id != 0x03 && id != 0x04 && id != 0x05) {
        return;                       /* error / status / string event */
    }
    if (tid >= TCH_MAX_SLOTS) {
        tid = 0;
    }
    slot = &ctx->State.Slots[tid];

    if (id == 0x04) {                 /* leave */
        slot->Active = 0;
        return;
    }

    x = (USHORT)(((USHORT)ev[1] << 4) | ((ev[3] & 0xF0) >> 4));
    y = (USHORT)(((USHORT)ev[2] << 4) | (ev[3] & 0x0F));

    if (ev[4] == 255) {               /* palm -> release all */
        TchClearSlots(ctx);
        return;
    }

    slot->Active  = 1;
    slot->TouchId = tid;
    slot->X       = x;
    slot->Y       = y;
    slot->Z       = ev[4];
    slot->Orient  = ev[5];
    slot->W       = ev[6];
    slot->H       = ev[7];
}

static VOID TchPoll(PDEV_CTX ctx)
{
    UCHAR cmd = 0x85;                 /* READ_ONE_EVENT */
    UCHAR ev[TCH_EVENT_SIZE];
    int   i;

    for (i = 0; i < 16; i++) {
        RtlZeroMemory(ev, sizeof(ev));
        if (!NT_SUCCESS(TchSpbRead(ctx, &cmd, 1, ev, sizeof(ev)))) {
            ctx->State.IoErrors++;
            return;
        }
        if (ctx->State.RawLen == 0) {
            RtlCopyMemory(ctx->State.Raw, ev, sizeof(ev));
            ctx->State.RawLen = sizeof(ev);
        }
        if (ev[0] == 0) {
            return;                   /* no more events */
        }
        TchParseEvent(ctx, ev);
    }
}

static VOID TchInit(PDEV_CTX ctx)
{
    UCHAR reset[4] = { 0xB6, 0x00, 0x28, 0x80 };
    UCHAR inten[4] = { 0xB6, 0x00, 0x2C, 0x48 };
    UCHAR sense    = 0x93;
    UCHAR cmd      = 0x85;
    UCHAR ev[TCH_EVENT_SIZE];
    int   i;

    ctx->State.Inited = 0;
    ctx->State.Step   = 1;
    ctx->State.Inits++;

    if (!NT_SUCCESS(TchSpbWrite(ctx, reset, sizeof(reset)))) {
        ctx->State.Step = 2;          /* reset write failed */
        ctx->State.IoErrors++;
        return;
    }
    TchSleep(130);

    ctx->State.Step = 3;
    for (i = 0; i < 40; i++) {
        RtlZeroMemory(ev, sizeof(ev));
        if (!NT_SUCCESS(TchSpbRead(ctx, &cmd, 1, ev, sizeof(ev)))) {
            ctx->State.IoErrors++;
            TchSleep(20);
            continue;
        }
        RtlCopyMemory(ctx->State.Raw, ev, sizeof(ev));
        ctx->State.RawLen = sizeof(ev);
        if (ev[0] == 0x10) {          /* EVENTID_CONTROLLER_READY */
            break;
        }
        TchSleep(50);
        ctx->State.ReadyRetries++;
    }
    if (i >= 40) {
        ctx->State.Step = 7;          /* ready event not seen: continue anyway */
    }

    ctx->State.Step = 5;
    TchSpbWrite(ctx, &sense, 1);      /* SENSEON */
    TchSleep(10);
    TchSpbWrite(ctx, inten, sizeof(inten));   /* INT enable */

    ctx->State.Reserved0[0] = (UCHAR)(ctx->BusProbe & 0xFF);
    ctx->State.Reserved0[1] = (UCHAR)((ctx->BusProbe >> 16) & 0xFF);
    ctx->State.Inited = 1;
    ctx->State.Step   = 6;
}

/* ---------------- WDF plumbing ---------------- */

static VOID TchService(PDEV_CTX ctx)
{
    if (ctx->State.Inited) {
        TchPoll(ctx);
    } else if (++ctx->IdleTicks >= 20) {       /* retry init when idle */
        ctx->IdleTicks = 0;
        TchInit(ctx);
    }
}

/* ---- INT line liveness: count GPIO125 interrupts (chip asserts on boot) ---- */
static BOOLEAN EvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDEV_CTX ctx = TchGetCtx(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(MessageID);
    InterlockedIncrement(&ctx->IrqCount);
    return TRUE;
}

static NTSTATUS EvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw, WDFCMRESLIST ResourcesTranslated)
{
    PDEV_CTX ctx = TchGetCtx(Device);
    ULONG    i, count;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (d == NULL) {
            continue;
        }
        if (d->Type == CmResourceTypeConnection &&
            d->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            d->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) {
            ctx->PeripheralId.LowPart  = d->u.Connection.IdLowPart;
            ctx->PeripheralId.HighPart = d->u.Connection.IdHighPart;
            ctx->ConnectionFound = TRUE;
        }
        if (d->Type == CmResourceTypeConnection &&
            d->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
            d->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO) {
            if (ctx->GpioCount < 4) {
                ctx->GpioId[ctx->GpioCount].LowPart  = d->u.Connection.IdLowPart;
                ctx->GpioId[ctx->GpioCount].HighPart = d->u.Connection.IdHighPart;
                ctx->GpioCount++;
            }
        }
    }
    return STATUS_SUCCESS;
}

/* ---- TLMM GPIO power sequencing (VDD_EN=85, VIO_EN=86, RESET=89) ---- */
#define TLMM_BASE_PHYS  0x03400000
#define TLMM_SIZE       0x00C00000

static VOID TchGpioDrive(PVOID base, ULONG pin, ULONG value)
{
    PUCHAR r = (PUCHAR)base + (0x1000 * pin);
    ULONG  cfg;

    cfg  = *(volatile ULONG *)(r + 0x0);
    cfg &= ~0x3Fu;              /* pull=none, func=0 (GPIO) */
    cfg |= (1u << 9);           /* output enable */
    *(volatile ULONG *)(r + 0x0) = cfg;

    {
        ULONG io = *(volatile ULONG *)(r + 0x4);
        if (value) { io |= 2u; } else { io &= ~2u; }
        *(volatile ULONG *)(r + 0x4) = io;
    }
}

static VOID TchPowerUp(PDEV_CTX ctx)
{
    PHYSICAL_ADDRESS pa;
    PVOID base;

    pa.QuadPart = TLMM_BASE_PHYS;
    base = MmMapIoSpace(pa, TLMM_SIZE, MmNonCached);
    if (base == NULL) {
        ctx->State.Step = 0x50;      /* TLMM map failed */
        return;
    }

    TchGpioDrive(base, 85, 1);       /* VDD_EN high */
    TchGpioDrive(base, 86, 1);       /* VIO_EN high */
    TchSleep(15);

    TchGpioDrive(base, 89, 0);       /* RESET low  */
    TchSleep(20);
    TchGpioDrive(base, 89, 1);       /* RESET high */
    TchSleep(150);

    {
        static const ULONG dump[10] = { 20, 21, 24, 25, 85, 86, 89, 125, 143, 144 };
        int k;
        RtlZeroMemory(ctx->Dbg, sizeof(ctx->Dbg));
        for (k = 0; k < 10; k++) {
            PUCHAR rr = (PUCHAR)base + (0x1000 * dump[k]);
            ULONG cfg = *(volatile ULONG *)(rr + 0x0);
            ULONG io  = *(volatile ULONG *)(rr + 0x4);
            ctx->Dbg[k * 4 + 0] = (UCHAR)dump[k];
            ctx->Dbg[k * 4 + 1] = (UCHAR)((cfg >> 2) & 0x0F);   /* func */
            ctx->Dbg[k * 4 + 2] = (UCHAR)((cfg >> 9) & 0x01);   /* OE   */
            ctx->Dbg[k * 4 + 3] = (UCHAR)(io & 0x03);           /* in/out */
        }
    }

    MmUnmapIoSpace(base, TLMM_SIZE);
    ctx->Powered = TRUE;
    ctx->State.Step = 0x51;          /* powered and out of reset */
}
/* ---- GPIO I/O through the OS GPIO client (ResourceHub connection) ---- */

static VOID TchHubPath(WCHAR *pathBuf, LARGE_INTEGER id)
{
    static const WCHAR hubPrefix[] = L"\\Device\\RESOURCE_HUB\\";
    ULONGLONG v = ((ULONGLONG)id.HighPart << 32) | id.LowPart;
    ULONG i;

    RtlZeroMemory(pathBuf, RESOURCE_HUB_PATH_CHARS * sizeof(WCHAR));
    RtlCopyMemory(pathBuf, hubPrefix, sizeof(hubPrefix) - sizeof(WCHAR));
    for (i = 0; i < 16; i++) {
        ULONG nib = (ULONG)((v >> ((15 - i) * 4)) & 0xF);
        pathBuf[(sizeof(hubPrefix) / sizeof(WCHAR) - 1) + i] =
            (WCHAR)(nib < 10 ? (L'0' + nib) : (L'a' + nib - 10));
    }
}

/* one pin per connection -> bit0 of a single byte */
static NTSTATUS TchGpioXfer(PDEV_CTX ctx, LARGE_INTEGER id, BOOLEAN write, UCHAR *byte)
{
    WDFIOTARGET      t   = WDF_NO_HANDLE;
    WDFREQUEST       req = WDF_NO_HANDLE;
    WDFMEMORY        mem = WDF_NO_HANDLE;
    WDF_OBJECT_ATTRIBUTES oa;
    WDF_IO_TARGET_OPEN_PARAMS op;
    WDF_REQUEST_SEND_OPTIONS so;
    UNICODE_STRING   path;
    WCHAR            buf[RESOURCE_HUB_PATH_CHARS];
    NTSTATUS         st;

    TchHubPath(buf, id);
    path.Buffer        = buf;
    path.MaximumLength = sizeof(buf);
    path.Length        = (USHORT)(((sizeof(L"\\Device\\RESOURCE_HUB\\") / sizeof(WCHAR) - 1) + 16) * sizeof(WCHAR));

    st = WdfIoTargetCreate(ctx->Device, WDF_NO_OBJECT_ATTRIBUTES, &t);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&op, &path, GENERIC_READ | GENERIC_WRITE);
    op.ShareAccess       = FILE_SHARE_READ | FILE_SHARE_WRITE;
    op.CreateDisposition = FILE_OPEN;
    op.FileAttributes    = FILE_ATTRIBUTE_NORMAL;

    st = WdfIoTargetOpen(t, &op);
    if (!NT_SUCCESS(st)) {
        WdfObjectDelete(t);
        return st;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&oa);
    st = WdfRequestCreate(&oa, t, &req);
    if (!NT_SUCCESS(st)) {
        WdfIoTargetClose(t);
        WdfObjectDelete(t);
        return st;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&oa);
    oa.ParentObject = req;
    st = WdfMemoryCreatePreallocated(&oa, byte, 1, &mem);
    if (NT_SUCCESS(st)) {
        if (write) {
            st = WdfIoTargetFormatRequestForIoctl(t, req, IOCTL_GPIO_WRITE_PINS, mem, NULL, mem, NULL);
        } else {
            st = WdfIoTargetFormatRequestForIoctl(t, req, IOCTL_GPIO_READ_PINS, NULL, NULL, mem, NULL);
        }
    }
    if (NT_SUCCESS(st)) {
        st = WdfRequestAllocateTimer(req);
    }
    if (NT_SUCCESS(st)) {
        WDF_REQUEST_SEND_OPTIONS_INIT(&so, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&so, WDF_REL_TIMEOUT_IN_SEC(5));
        WdfRequestSend(req, t, &so);
        st = WdfRequestGetStatus(req);
    }

    WdfObjectDelete(req);
    WdfIoTargetClose(t);
    WdfObjectDelete(t);
    return st;
}

/* LG sequence: VDD_EN(85)=1, VIO_EN(86)=1, 5 ms, RESET(89)=0 20 ms, =1, 150 ms */
static VOID TchGpioPower(PDEV_CTX ctx)
{
    /* Windows may reorder the GpioIo descriptors, so the sequence never
     * assumes "slot 0 == VDD".  Every writable pin is driven low (and the
     * pad level read back to prove the write physically landed), then all
     * are driven high, pulsed low again, and finally held high. */
    UCHAR    one = 1, zero = 0;
    NTSTATUS ws[4];
    UCHAR    rbLow[4], rbHigh[4];
    ULONG    i, v;

    for (i = 0; i < 4; i++) {
        ws[i] = STATUS_NOT_FOUND;
        rbLow[i] = 0xEE;
        rbHigh[i] = 0xEE;
    }

    /* 1. drive everything low, then read the pads back */
    for (i = 0; i < ctx->GpioCount && i < 4; i++) {
        ws[i] = TchGpioXfer(ctx, ctx->GpioId[i], TRUE, &zero);
    }
    TchSleep(20);
    for (i = 0; i < ctx->GpioCount && i < 4; i++) {
        TchGpioXfer(ctx, ctx->GpioId[i], FALSE, &rbLow[i]);
    }

    /* 2. rails on */
    for (i = 0; i < ctx->GpioCount && i < 4; i++) {
        TchGpioXfer(ctx, ctx->GpioId[i], TRUE, &one);
    }
    TchSleep(10);

    /* 3. reset pulse on every pin (only the reset pin reacts) */
    for (i = 0; i < ctx->GpioCount && i < 4; i++) {
        TchGpioXfer(ctx, ctx->GpioId[i], TRUE, &zero);
    }
    TchSleep(20);
    for (i = 0; i < ctx->GpioCount && i < 4; i++) {
        TchGpioXfer(ctx, ctx->GpioId[i], TRUE, &one);
    }
    TchSleep(150);

    for (i = 0; i < ctx->GpioCount && i < 4; i++) {
        TchGpioXfer(ctx, ctx->GpioId[i], FALSE, &rbHigh[i]);
    }

    for (i = 0; i < 4; i++) {
        v = (ULONG)ws[i];
        RtlCopyMemory(&ctx->Dbg[i * 4], &v, 4);
    }
    RtlCopyMemory(&ctx->Dbg[20], rbLow, 4);
    RtlCopyMemory(&ctx->Dbg[16], rbHigh, 4);
    ctx->Dbg[24] = (UCHAR)ctx->GpioCount;
}

/* read-only MMIO probes: is the TLMM window readable, is QUP5 alive */
static VOID TchMmioProbe(PDEV_CTX ctx)
{
    PHYSICAL_ADDRESS pa;
    PVOID            m;
    ULONG            v;

    pa.QuadPart = 0x03400000;
    m = MmMapIoSpace(pa, 0x2000 * 126, MmNonCached);
    if (m) {
        v = *(volatile ULONG *)((PUCHAR)m + 0x1000 * 85);
        RtlCopyMemory(&ctx->Dbg[28], &v, 4);
        v = *(volatile ULONG *)((PUCHAR)m + 0x1000 * 85 + 0x4);
        RtlCopyMemory(&ctx->Dbg[32], &v, 4);
        v = *(volatile ULONG *)((PUCHAR)m + 0x1000 * 125);
        RtlCopyMemory(&ctx->Dbg[36], &v, 4);
        v = *(volatile ULONG *)((PUCHAR)m + 0x1000 * 125 + 0x4);
        RtlCopyMemory(&ctx->Dbg[40], &v, 4);
        MmUnmapIoSpace(m, 0x2000 * 126);
    } else {
        ctx->Dbg[27] = 0xE0;
    }

    pa.QuadPart = 0x0C179000;
    m = MmMapIoSpace(pa, 0x1000, MmNonCached);
    if (m) {
        v = *(volatile ULONG *)m;
        RtlCopyMemory(&ctx->Dbg[56], &v, 4);
        MmUnmapIoSpace(m, 0x1000);
    } else {
        ctx->Dbg[55] = 0xE0;
    }
}

static VOID TchIntTest(PDEV_CTX ctx);
static VOID TchVhfCreate(PDEV_CTX ctx);

static VOID TchBringUp(PDEV_CTX ctx)      /* PASSIVE level, caller holds ctx->Lock */
{
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    WCHAR pathBuf[RESOURCE_HUB_PATH_CHARS];
    UNICODE_STRING devicePath;
    NTSTATUS status;

    ctx->State.Step = 10;
    /* diagnostics: expose the I2C connection id to user mode */
    RtlCopyMemory(ctx->State.Raw, &ctx->PeripheralId, sizeof(LARGE_INTEGER));
    ctx->State.RawLen = sizeof(LARGE_INTEGER);

    /* power the panel-side rails / release reset through the OS GPIO client */
    TchGpioPower(ctx);

    if (!ctx->ConnectionFound) {
        ctx->State.Step = 11;            /* no I2C connection resource */
        return;
    }

    /* \Device\ResourceHub\<16 hex digits>  (built without CRT printf) */
    {
        static const WCHAR hubPrefix[] = L"\\Device\\RESOURCE_HUB\\";
        ULONGLONG id = ((ULONGLONG)ctx->PeripheralId.HighPart << 32) | ctx->PeripheralId.LowPart;
        ULONG i;

        RtlZeroMemory(pathBuf, sizeof(pathBuf));
        RtlCopyMemory(pathBuf, hubPrefix, sizeof(hubPrefix) - sizeof(WCHAR));
        for (i = 0; i < 16; i++) {
            ULONG nib = (ULONG)((id >> ((15 - i) * 4)) & 0xF);
            pathBuf[(sizeof(hubPrefix) / sizeof(WCHAR) - 1) + i] =
                (WCHAR)(nib < 10 ? (L'0' + nib) : (L'a' + nib - 10));
        }
        devicePath.Buffer        = pathBuf;
        devicePath.Length        = (USHORT)(((sizeof(hubPrefix) / sizeof(WCHAR)) - 1 + 16) * sizeof(WCHAR));
        devicePath.MaximumLength = sizeof(pathBuf);
    }

    if (ctx->Spb == WDF_NO_HANDLE) {
        status = WdfIoTargetCreate(ctx->Device, WDF_NO_OBJECT_ATTRIBUTES, &ctx->Spb);
        if (!NT_SUCCESS(status)) {
            ctx->State.Step = 12;
            ctx->State.ReadyRetries = (ULONG)status;
            return;
        }
    }

    if (!ctx->SpbOpen) {
        WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams, &devicePath, GENERIC_READ | GENERIC_WRITE);
        openParams.ShareAccess       = FILE_SHARE_READ | FILE_SHARE_WRITE;
        openParams.CreateDisposition = FILE_OPEN;
        openParams.FileAttributes    = FILE_ATTRIBUTE_NORMAL;

        status = WdfIoTargetOpen(ctx->Spb, &openParams);
        if (!NT_SUCCESS(status)) {
            ctx->State.Step = 13;        /* SPB open failed; code in readyRetries */
            ctx->State.ReadyRetries = (ULONG)status;
            return;
        }
        ctx->SpbOpen = TRUE;
    }

    TchVhfCreate(ctx);       /* second chance: device is started and powered now */
    TchInit(ctx);
    /* debug snapshot goes to Raw (Slots must stay clean now that they feed HID) */
    RtlCopyMemory(ctx->State.Raw, ctx->Dbg, 32);
    if (ctx->State.RawLen == 0) { ctx->State.RawLen = 32; }

    /* diagnostic: C1 = HID/VHF live, else create/start status low+high bytes */
    ctx->State.Reserved0[0] = ctx->VhfStarted ? 0xC1
                             : (UCHAR)(ctx->VhfErr ? ctx->VhfErr : 0xE0);
    ctx->State.Reserved0[1] = (UCHAR)ctx->VhfErr2;
}

/* sample the pin levels, fire an FTS software reset, sample again */
static VOID TchIntTest(PDEV_CTX ctx)
{
    UCHAR    lvA[4], lvB[4], lvC[4], ev[8];
    UCHAR    cmd[4];
    UCHAR    reg = 0x85;
    NTSTATUS st;
    ULONG    i, v;

    for (i = 0; i < 4; i++) { lvA[i] = lvB[i] = lvC[i] = 0xEE; }

    for (i = 0; i < ctx->GpioCount && i < 4; i++) {
        TchGpioXfer(ctx, ctx->GpioId[i], FALSE, &lvA[i]);
    }
    RtlCopyMemory(&ctx->Dbg[28], lvA, 4);

    cmd[0] = 0xB6; cmd[1] = 0x00; cmd[2] = 0x28; cmd[3] = 0x80;   /* FTS system reset */
    st = TchSpbWrite(ctx, cmd, 4);
    v = (ULONG)st; RtlCopyMemory(&ctx->Dbg[36], &v, 4);

    TchSleep(120);
    for (i = 0; i < ctx->GpioCount && i < 4; i++) {
        TchGpioXfer(ctx, ctx->GpioId[i], FALSE, &lvB[i]);
    }
    RtlCopyMemory(&ctx->Dbg[32], lvB, 4);

    RtlZeroMemory(ev, sizeof(ev));
    st = TchSpbRead(ctx, &reg, 1, ev, sizeof(ev));
    v = (ULONG)st; RtlCopyMemory(&ctx->Dbg[40], &v, 4);
    RtlCopyMemory(ctx->State.Raw, ev, 8);
    ctx->State.RawLen = 8;

    TchSleep(100);
    for (i = 0; i < ctx->GpioCount && i < 4; i++) {
        TchGpioXfer(ctx, ctx->GpioId[i], FALSE, &lvC[i]);
    }
    RtlCopyMemory(&ctx->Dbg[44], lvC, 4);
}

static VOID TchThreadStart(PDEV_CTX ctx);
static VOID TchThreadStopNow(PDEV_CTX ctx);

static NTSTATUS EvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PDEV_CTX ctx = TchGetCtx(Device);

    UNREFERENCED_PARAMETER(PreviousState);

    ctx->State.Step = 1;
    TchThreadStart(ctx);
    return STATUS_SUCCESS;
}

static NTSTATUS EvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PDEV_CTX ctx = TchGetCtx(Device);

    UNREFERENCED_PARAMETER(TargetState);

    TchThreadStopNow(ctx);

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Spb != WDF_NO_HANDLE && ctx->SpbOpen) {
        WdfIoTargetClose(ctx->Spb);
        ctx->SpbOpen = FALSE;
    ctx->Powered = FALSE;
    }
    ctx->State.Inited = 0;
    TchClearSlots(ctx);
    WdfWaitLockRelease(ctx->Lock);

    return STATUS_SUCCESS;
}
static NTSTATUS EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    PDEV_CTX ctx = TchGetCtx(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    TchThreadStopNow(ctx);

    if (ctx->Spb != WDF_NO_HANDLE) {
        WdfIoTargetClose(ctx->Spb);
        WdfObjectDelete(ctx->Spb);
        ctx->Spb = WDF_NO_HANDLE;
    }
    ctx->ConnectionFound = FALSE;
    return STATUS_SUCCESS;
}

static VOID EvtIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutputBufferLength,
                               size_t InputBufferLength, ULONG IoControlCode)
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PDEV_CTX  ctx = TchGetCtx(device);
    NTSTATUS  status = STATUS_INVALID_DEVICE_REQUEST;
    size_t    outLen = 0;

    switch (IoControlCode) {
    case IOCTL_TCH_GET_STATE: {
        PTCH_STATE out = NULL;
        if (OutputBufferLength < sizeof(TCH_STATE)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(TCH_STATE), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (!ctx->SpbOpen) {
            TchBringUp(ctx);
        } else {
            TchService(ctx);
        }
        RtlCopyMemory(out, &ctx->State, sizeof(TCH_STATE));
        WdfWaitLockRelease(ctx->Lock);
        outLen = sizeof(TCH_STATE);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_TCH_REINIT:
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (!ctx->SpbOpen) {
            TchBringUp(ctx);
        }
        TchClearSlots(ctx);
        TchInit(ctx);
        WdfWaitLockRelease(ctx->Lock);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_TCH_BIGREAD: {
        /* one register read of <in->len> bytes, straight into the output
         * buffer, so user mode can time it and see whether the duration
         * scales with the byte count (real bus) or stays flat (fake). */
        UCHAR cmd[1];
        PVOID obuf = NULL;
        size_t olen = 0;
        ULONG want = 8;

        status = WdfRequestRetrieveInputBuffer(Request, 1, &obuf, NULL);
        if (NT_SUCCESS(status) && InputBufferLength >= 1) {
            want = *(ULONG *)obuf;
            if (want > 1024) { want = 1024; }
            if (want < 1)    { want = 1; }
        }
        status = WdfRequestRetrieveOutputBuffer(Request, want, &obuf, &olen);
        if (!NT_SUCCESS(status)) {
            break;
        }
        RtlZeroMemory(obuf, want);
        cmd[0] = 0x85;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (!ctx->SpbOpen) {
            TchBringUp(ctx);
        }
        status = TchSpbRead(ctx, cmd, 1, obuf, want);
        WdfWaitLockRelease(ctx->Lock);
        outLen = want;
        break;
    }

    case IOCTL_TCH_XFER: {
        PTCH_XFER_IN  in = NULL;
        PTCH_XFER_OUT out = NULL;
        {
            PUCHAR raw = ctx->State.Raw;
            RtlZeroMemory(raw, 32);
            *(ULONG*)(raw + 0)  = (ULONG)InputBufferLength;
            *(ULONG*)(raw + 4)  = (ULONG)OutputBufferLength;
            *(ULONG*)(raw + 8)  = (ULONG)IoControlCode;
            ctx->State.RawLen = 12;
        }
        if (InputBufferLength < sizeof(TCH_XFER_IN) || OutputBufferLength < sizeof(TCH_XFER_OUT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(TCH_XFER_IN), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(TCH_XFER_OUT), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status)) {
            break;
        }
        RtlZeroMemory(out, sizeof(TCH_XFER_OUT));
        out->Bytes = (in->CmdLen & 0xFFFF) | ((in->ReadLen & 0xFFFF) << 16);
        if (in->CmdLen == 0 || in->CmdLen > 8 || in->ReadLen > 64) {
            out->Status = STATUS_INVALID_PARAMETER;
            status = STATUS_SUCCESS;
            outLen = sizeof(TCH_XFER_OUT);
            break;
        }
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (!ctx->SpbOpen) {
            TchBringUp(ctx);
        }
        if (in->ReadLen == 0) {
            out->Status = TchSpbWrite(ctx, in->Cmd, in->CmdLen);
        } else {
            out->Status = TchSpbRead(ctx, in->Cmd, in->CmdLen, out->Data, in->ReadLen);
            out->Bytes  = in->ReadLen;
        }
        WdfWaitLockRelease(ctx->Lock);
        status = STATUS_SUCCESS;
        outLen = sizeof(TCH_XFER_OUT);
        break;
    }

    default:
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, outLen);
}

/* breadcrumb: record how far EvtDeviceAdd got, readable from user mode */
static VOID TchMark(WDFDEVICE device, ULONG code, NTSTATUS status)
{
    WDFKEY key = NULL;
    UNICODE_STRING stepName, statusName;

    RtlInitUnicodeString(&stepName, L"StartStep");
    RtlInitUnicodeString(&statusName, L"StartStatus");

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE,
                                            KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        WdfRegistryAssignULong(key, &stepName, code);
        WdfRegistryAssignULong(key, &statusName, (ULONG)status);
        WdfRegistryClose(key);
    }
}

/* ======================= HID reporting over VHF ======================= */

#define TCH_MAXX      1439
#define TCH_MAXY      2879
#define TCH_PHYS_X     648      /* 0.01 cm units: 2.55 in panel width  */
#define TCH_PHYS_Y    1296      /* 0.01 cm units: 5.10 in panel height */
#define TCH_REPORTID      0x01
#define TCH_MAXCNT_ID     0x02

#define LE16(v) (UCHAR)((v) & 0xFF), (UCHAR)(((v) >> 8) & 0xFF)

#define TCH_FINGER_COLL(maxx, maxy)                                            \
    0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02,                                        \
    0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,    \
    0x95, 0x07, 0x81, 0x03,                                                    \
    0x09, 0x51, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,                \
    0x05, 0x01, 0x75, 0x10, 0x55, 0x0E, 0x65, 0x11, 0x35, 0x00,                \
    0x26, LE16(maxx), 0x46, LE16(TCH_PHYS_X), 0x09, 0x30, 0x81, 0x02,          \
    0x26, LE16(maxy), 0x46, LE16(TCH_PHYS_Y), 0x09, 0x31, 0x81, 0x02,          \
    0x55, 0x00, 0x65, 0x00, 0x45, 0x00, 0xC0

static const UCHAR TchHidDesc[] = {
    0x05, 0x0D,             /* Usage Page (Digitizer)              */
    0x09, 0x04,             /* Usage (Touch Screen)                */
    0xA1, 0x01,             /* Collection (Application)            */
    0x85, TCH_REPORTID,     /*   Report ID 1                       */
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    TCH_FINGER_COLL(TCH_MAXX, TCH_MAXY),
    0x05, 0x0D,                                 /* Usage Page (Digitizer) */
    0x09, 0x54, 0x15, 0x00, 0x25, TCH_MAX_SLOTS,/* Contact Count, Input   */
    0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x09, 0x56,                                 /* Scan Time, Input       */
    0x55, 0x0C, 0x66, 0x01, 0x10,               /* Unit exp -4, seconds   */
    0x47, 0xFF, 0xFF, 0x00, 0x00,               /* Physical Max 65535     */
    0x27, 0xFF, 0xFF, 0x00, 0x00,               /* Logical Max 65535      */
    0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
    0x55, 0x00, 0x65, 0x00, 0x45, 0x00,
    0xC0,                                       /* End Collection (Touch Screen) */

    /* ---- feature report: Device Configuration (must be its own top-level
            collection, otherwise Windows classifies the digitizer as a pen
            and never enables touch gestures) ---- */
    0x05, 0x0D,                                 /* Usage Page (Digitizer) */
    0x09, 0x0E,                                 /* Usage (Device Configuration) */
    0xA1, 0x01,                                 /* Collection (Application) */
    0x85, TCH_MAXCNT_ID,                        /*   Report ID 2 (feature) */
    0x09, 0x23,                                 /*   Usage (Device Settings) */
    0xA1, 0x02,                                 /*   Collection (Logical) */
    0x09, 0x52, 0x15, 0x00, 0x25, 0x0A,         /*     Device Mode        */
    0x75, 0x08, 0x95, 0x01, 0xB1, 0x02,
    0x09, 0x53, 0x25, 0x7F,                     /*     Device Identifier  */
    0x75, 0x08, 0x95, 0x01, 0xB1, 0x02,
    0x09, 0x55, 0x25, TCH_MAX_SLOTS,            /*     Contact Count Max  */
    0x75, 0x08, 0x95, 0x01, 0xB1, 0x02,
    0x09, 0x57, 0x15, 0x00, 0x25, 0x01,         /*     Surface Switch     */
    0x75, 0x01, 0x95, 0x01, 0xB1, 0x02,
    0x09, 0x58, 0x25, 0x01,                     /*     Button Switch      */
    0x75, 0x01, 0x95, 0x01, 0xB1, 0x02,
    0x09, 0x59, 0x25, 0x01,                     /*     Pad Type           */
    0x75, 0x01, 0x95, 0x01, 0xB1, 0x02,
    0x75, 0x05, 0x95, 0x01, 0xB1, 0x03,         /*     padding (5 bits)   */
    0xC0,                                       /*   End Collection (Logical) */
    0xC0                                        /* End Collection (Application) */
};

#pragma pack(push, 1)
typedef struct _TCH_FINGER {
    UCHAR  Tip;
    UCHAR  Id;
    USHORT X;
    USHORT Y;
} TCH_FINGER;

typedef struct _TCH_REPORT {
    UCHAR      ReportId;
    TCH_FINGER Finger[TCH_MAX_SLOTS];
    USHORT     ScanTime;
    UCHAR      Count;
} TCH_REPORT;
#pragma pack(pop)

static VOID EvtVhfGetFeature(PVOID ClientContext, VHFOPERATIONHANDLE Op,
                             PVOID OpContext, PHID_XFER_PACKET Packet)
{
    NTSTATUS status = STATUS_INVALID_PARAMETER;

    UNREFERENCED_PARAMETER(ClientContext);
    UNREFERENCED_PARAMETER(OpContext);

    if (Packet->reportId == TCH_MAXCNT_ID && Packet->reportBufferLen >= 5) {
        /* Device Configuration feature: mode, id, max contacts, switches */
        Packet->reportBuffer[0] = TCH_MAXCNT_ID;
        Packet->reportBuffer[1] = 0x02;          /* Device Mode = multi input */
        Packet->reportBuffer[2] = 0x00;          /* Device Identifier         */
        Packet->reportBuffer[3] = TCH_MAX_SLOTS; /* Contact Count Maximum     */
        Packet->reportBuffer[4] = 0x01;          /* Surface Switch = 1        */
        status = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(Op, status);
}

static VOID TchVhfCreate(PDEV_CTX ctx)
{
    VHF_CONFIG cfg;
    NTSTATUS   status;

    if (ctx->VhfStarted) {
        return;
    }
    /* VhfCreate once; a failed VhfStart may be retried on a later pass */
    if (ctx->Vhf == NULL) {
        VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(ctx->Device),
                        (USHORT)sizeof(TchHidDesc), (PUCHAR)TchHidDesc);
        cfg.VhfClientContext               = ctx;
        cfg.VendorID                       = 0x1E5C;   /* LG */
        cfg.ProductID                      = 0x0001;
        cfg.VersionNumber                  = 0x0001;
        cfg.EvtVhfAsyncOperationGetFeature = EvtVhfGetFeature;

        status = VhfCreate(&cfg, &ctx->Vhf);
        ctx->VhfErr = (UCHAR)(status & 0xFF);
        if (!NT_SUCCESS(status)) {
            ctx->Vhf = NULL;
            return;
        }
    }
    status = VhfStart(ctx->Vhf);
    ctx->VhfErr2 = (UCHAR)(status & 0xFF);
    if (NT_SUCCESS(status)) {
        ctx->VhfStarted = TRUE;
    }
}

/* one HID report per poll cycle, only when the picture changed */
static VOID TchSubmitReport(PDEV_CTX ctx)
{
    TCH_REPORT      rpt;
    HID_XFER_PACKET pkt;
    ULONG           i, n = 0;
    ULONG           sig = 0;

    if (!ctx->VhfStarted) {
        return;
    }
    RtlZeroMemory(&rpt, sizeof(rpt));
    rpt.ReportId = TCH_REPORTID;

    for (i = 0; i < TCH_MAX_SLOTS; i++) {
        TCH_SLOT *s = &ctx->State.Slots[i];

        if (!s->Active || n >= TCH_MAX_SLOTS) {
            continue;
        }
        rpt.Finger[n].Tip = 1;
        rpt.Finger[n].Id  = (UCHAR)(s->TouchId & 0x0F);
        rpt.Finger[n].X   = (USHORT)(s->X > TCH_MAXX ? TCH_MAXX : s->X);
        rpt.Finger[n].Y   = (USHORT)(s->Y > TCH_MAXY ? TCH_MAXY : s->Y);
        sig = sig * 131 + ((ULONG)rpt.Finger[n].X << 11) + rpt.Finger[n].Y
              + (ULONG)rpt.Finger[n].Id * 7;
        n++;
    }
    rpt.Count    = (UCHAR)n;
    ctx->ScanTicks += 70;                                     /* ~7 ms since last report, 100 us units */
    rpt.ScanTime = (USHORT)ctx->ScanTicks;
    sig          = sig * 131 + n;

    if (sig == ctx->LastSig) {
        return;                       /* nothing moved, Windows already knows */
    }
    ctx->LastSig = sig;

    pkt.reportBuffer    = (PUCHAR)&rpt;
    pkt.reportBufferLen = sizeof(rpt);
    pkt.reportId        = TCH_REPORTID;
    VhfReadReportSubmit(ctx->Vhf, &pkt);
}

static KSTART_ROUTINE TchPollThread;

static VOID TchPollThread(PVOID Context)
{
    PDEV_CTX ctx = (PDEV_CTX)Context;

    while (!ctx->ThreadStop) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (!ctx->SpbOpen) {
            if (ctx->IdleTicks++ >= 20) {
                ctx->IdleTicks = 0;
                TchBringUp(ctx);
            }
        } else {
            TchService(ctx);
            if (ctx->State.Inited) {
                TchSubmitReport(ctx);
            }
        }
        WdfWaitLockRelease(ctx->Lock);
        TchSleep(6);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID TchThreadStart(PDEV_CTX ctx)
{
    HANDLE   h = NULL;
    NTSTATUS status;

    if (ctx->Thread) {
        return;
    }
    InterlockedExchange(&ctx->ThreadStop, 0);
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                  TchPollThread, ctx);
    if (!NT_SUCCESS(status)) {
        return;
    }
    status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, NULL, KernelMode,
                                       (PVOID *)&ctx->Thread, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(status)) {
        ctx->Thread = NULL;
    }
}

static VOID TchThreadStopNow(PDEV_CTX ctx)
{
    if (ctx->Thread) {
        InterlockedExchange(&ctx->ThreadStop, 1);
        KeWaitForSingleObject(ctx->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ctx->Thread);
        ctx->Thread = NULL;
    }
}

static NTSTATUS EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDFDEVICE  device;
    PDEV_CTX   ctx;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG   queueConfig;
    NTSTATUS   status;

    UNREFERENCED_PARAMETER(Driver);

    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    {
        WDF_PNPPOWER_EVENT_CALLBACKS pnp;

        WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
        pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
        pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
        pnp.EvtDeviceD0Entry         = EvtD0Entry;
        pnp.EvtDeviceD0Exit          = EvtD0Exit;
        WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);
    }

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEV_CTX);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = TchGetCtx(device);
    ctx->Device = device;
    ctx->Spb    = WDF_NO_HANDLE;
    ctx->Timer  = WDF_NO_HANDLE;
    ctx->SpbOpen = FALSE;
    ctx->Powered = FALSE;

    TchMark(device, 1, 0);

    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->Lock);
    if (!NT_SUCCESS(status)) {
        TchMark(device, 0x101, status);
        return STATUS_SUCCESS;
    }
    TchMark(device, 2, 0);

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = EvtIoDeviceControl;
    status = WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        TchMark(device, 0x103, status);
        return STATUS_SUCCESS;
    }
    TchMark(device, 4, 0);

    {
        UNICODE_STRING linkName;

        RtlInitUnicodeString(&linkName, L"\\DosDevices\\Lgv30Tch");
        status = WdfDeviceCreateSymbolicLink(device, &linkName);
    }
    if (!NT_SUCCESS(status)) {
        TchMark(device, 0x104, status);
    } else {
        TchMark(device, 5, 0);
    }

    /* expose the panel to Windows as a HID touch screen, then start the
     * kernel-side poll loop that feeds it (no user-mode helper needed) */
    TchVhfCreate(ctx);
    TchThreadStart(ctx);
    ctx->State.Reserved0[0] = ctx->VhfStarted ? 0xC1 : (UCHAR)(0xE0 | ctx->VhfErr);

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attrs;

    WDF_DRIVER_CONFIG_INIT(&config, EvtDeviceAdd);
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);

    return WdfDriverCreate(DriverObject, RegistryPath, &attrs, &config, WDF_NO_HANDLE);
}
