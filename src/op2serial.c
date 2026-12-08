/* SPDX-License-Identifier: Apache-2.0
 * op2serial32 - SAE J2534-1 v04.04 PassThru DLL for the Tactrix OpenPort 2.0
 * over the Windows in-box CDC-ACM driver (usbser.sys -> COMx).
 *
 * No kernel driver, no driver package, no signature: works on Windows ARM64
 * (x86 DLL under emulation) and x86/x64 Windows alike.
 *
 * Wire protocol: libj2534_openport2 (roffe, Apache-2.0) for command framing
 * (trailing sequence number, att timeout, ato slot); nc-flash-j2534
 * (cdufresne81, BSD-3) for atf/atk/aty layouts and RX record types.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <setupapi.h>
#include <devguid.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include "j2534.h"
#include "op2proto.h"

#define API __declspec(dllexport) long __stdcall
#define DLL_VERSION "op2serial32 1.0.0"
#define API_VERSION "04.04"

#define MAX_PROTO     10          /* channel id == protocol id (3..6) */
#define MAX_OPEN      3           /* firmware slots */
#define MAX_FILTERS   16
#define MAX_PERIODIC  10
#define RXQ_CAP       512
#define REPLY_RING    32
#define DEVICE_ID     1

/* ------------------------------------------------------------------ state */

typedef struct {
    int in_use;
    uint32_t proto, flags, baud, slot;
    struct { int in_use; uint32_t dev_id; } filt[MAX_FILTERS];
    PASSTHRU_MSG *q;              /* ring */
    int qhead, qcount;
    unsigned long qdropped;
    op2_asm as;
} channel_t;

typedef struct {
    int in_use;
    uint32_t chan, interval;
    DWORD next_due;
    PASSTHRU_MSG msg;
} periodic_t;

static CRITICAL_SECTION g_api;    /* one API command in flight at a time */
static CRITICAL_SECTION g_rx;     /* stream, queues, replies */
static CONDITION_VARIABLE g_cv;   /* signalled on any RX activity */
static volatile LONG g_init_once;
static HMODULE g_self;

static HANDLE g_port = INVALID_HANDLE_VALUE;
static HANDLE g_reader, g_ticker;
static volatile LONG g_stop;
static int g_open, g_dead;
static char g_com[32];
static char g_fw[OP2_LINE_MAX];
static unsigned g_seq;
static op2_stream g_stream;
static channel_t g_ch[MAX_PROTO];
static periodic_t g_per[MAX_PERIODIC];
static op2_token g_rep[REPLY_RING];
static unsigned long g_rep_gen[REPLY_RING];
static unsigned long g_rep_count;
static char g_lasterr[80];

/* ----------------------------------------------------------------- logging */

static FILE *g_log;
static CRITICAL_SECTION g_logcs;

static void log_open(void)
{
    char path[MAX_PATH], dir[MAX_PATH];
    const char *env = getenv("OP2_J2534_LOG");
    DWORD v = 0, sz = sizeof(v);     /* off unless Logging=1: the log holds VIN and all traffic */
    HKEY k;
    if (g_log) return;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\PassThruSupport.04.04\\OpenPort 2.0 serial (op2serial32)",
                      0, KEY_READ | KEY_WOW64_32KEY, &k) == ERROR_SUCCESS) {
        RegQueryValueExA(k, "Logging", NULL, NULL, (BYTE *)&v, &sz);
        RegCloseKey(k);
    }
    if (env && *env) snprintf(path, sizeof(path), "%s", env);
    else {
        if (!v) return;
        if (!GetEnvironmentVariableA("LOCALAPPDATA", dir, sizeof(dir))) return;
        strncat(dir, "\\op2serial32", sizeof(dir) - strlen(dir) - 1);
        CreateDirectoryA(dir, NULL);
        snprintf(path, sizeof(path), "%s\\op2serial32.log", dir);
        {   /* rotate above 32 MB */
            WIN32_FILE_ATTRIBUTE_DATA fa;
            if (GetFileAttributesExA(path, GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 32u << 20) {
                char old[MAX_PATH + 4];
                snprintf(old, sizeof(old), "%s.1", path);
                MoveFileExA(path, old, MOVEFILE_REPLACE_EXISTING);
            }
        }
    }
    g_log = fopen(path, "a");
}

static void lg(const char *fmt, ...)
{
    va_list ap;
    SYSTEMTIME st;
    if (!g_log) return;
    GetLocalTime(&st);
    EnterCriticalSection(&g_logcs);
    fprintf(g_log, "%02d:%02d:%02d.%03d [%5lu] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
            GetCurrentThreadId());
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_logcs);
}

static void hex(char *out, size_t cap, const unsigned char *d, size_t n)
{
    size_t i, o = 0;
    out[0] = 0;
    for (i = 0; i < n && o + 4 < cap; i++) o += snprintf(out + o, cap - o, "%02X", d[i]);
    if (i < n && o + 4 < cap) snprintf(out + o, cap - o, "..");
}

static void lgmsg(const char *tag, const PASSTHRU_MSG *m)
{
    char h[200];
    if (!g_log || !m) return;
    hex(h, sizeof(h), m->Data, m->DataSize > PM_DATA_LEN ? PM_DATA_LEN : m->DataSize);
    lg("   %s proto=%u rx=%08X tx=%08X ts=%u n=%u %s", tag, m->ProtocolID, m->RxStatus, m->TxFlags,
       m->Timestamp, m->DataSize, h);
}

static long fail(long code, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_lasterr, sizeof(g_lasterr), fmt, ap);
    va_end(ap);
    lg("   -> err %ld: %s", code, g_lasterr);
    return code;
}

static long ok(void) { g_lasterr[0] = 0; return STATUS_NOERROR; }

static void init_once(void)
{
    if (InterlockedCompareExchange(&g_init_once, 1, 0) == 0) {
        InitializeCriticalSection(&g_api);
        InitializeCriticalSection(&g_rx);
        InitializeCriticalSection(&g_logcs);
        InitializeConditionVariable(&g_cv);
        InterlockedExchange(&g_init_once, 2);
    }
    while (g_init_once != 2) Sleep(0);
}

/* --------------------------------------------------------------- transport */

static int find_port(char *out, size_t n)
{
    HDEVINFO di = SetupDiGetClassDevsA(&GUID_DEVCLASS_PORTS, NULL, NULL, DIGCF_PRESENT);
    SP_DEVINFO_DATA dd;
    DWORD i;
    int found = 0;
    if (di == INVALID_HANDLE_VALUE) return 0;
    dd.cbSize = sizeof(dd);
    for (i = 0; !found && SetupDiEnumDeviceInfo(di, i, &dd); i++) {
        char hwid[1024] = {0}, name[32] = {0};
        DWORD sz = sizeof(name) - 1;
        HKEY k;
        if (!SetupDiGetDeviceRegistryPropertyA(di, &dd, SPDRP_HARDWAREID, NULL, (BYTE *)hwid, sizeof(hwid) - 2, NULL))
            continue;
        _strupr(hwid);
        if (!strstr(hwid, "VID_0403&PID_CC4D") && !strstr(hwid, "VID_0403&PID_CC4C")) continue;
        k = SetupDiOpenDevRegKey(di, &dd, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (k == INVALID_HANDLE_VALUE) continue;
        if (RegQueryValueExA(k, "PortName", NULL, NULL, (BYTE *)name, &sz) == ERROR_SUCCESS) {
            snprintf(out, n, "%s", name);
            found = 1;
        }
        RegCloseKey(k);
    }
    SetupDiDestroyDeviceInfoList(di);
    return found;
}

static int port_write(const void *d, DWORD n)
{
    OVERLAPPED ov;
    DWORD w = 0;
    BOOL r;
    if (g_port == INVALID_HANDLE_VALUE || g_dead) return 0;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    r = WriteFile(g_port, d, n, &w, &ov);
    if (!r && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, 3000) != WAIT_OBJECT_0) CancelIoEx(g_port, &ov);
        r = GetOverlappedResult(g_port, &ov, &w, TRUE);   /* wait until the kernel releases ov */
    }
    CloseHandle(ov.hEvent);
    if (!r || w != n) { lg("write failed err=%lu (%lu/%lu)", GetLastError(), w, n); return 0; }
    return 1;
}

static void rx_emit(void *ctx, const PASSTHRU_MSG *m)
{
    channel_t *c = (channel_t *)ctx;
    if (!c->q) return;
    if (c->qcount == RXQ_CAP) { c->qhead = (c->qhead + 1) % RXQ_CAP; c->qcount--; c->qdropped++; }
    c->q[(c->qhead + c->qcount) % RXQ_CAP] = *m;
    c->qcount++;
}

/* called with g_rx held */
static void rx_dispatch(void)
{
    op2_token t;
    while (op2_stream_next(&g_stream, &t)) {
        if (t.kind == OP2_TOK_REPLY) {
            unsigned long i = g_rep_count % REPLY_RING;
            if (t.type == 'e' && t.nargs < 2) { lg("RX async: %s", t.text); continue; }  /* no seq: never a reply */
            g_rep[i] = t;
            g_rep_gen[i] = ++g_rep_count;
        } else if (t.proto < MAX_PROTO && g_ch[t.proto].in_use) {
            channel_t *c = &g_ch[t.proto];
            if (g_log) {
                char h[120];
                hex(h, sizeof(h), t.rest, t.restlen);
                lg("RX rec ar%u type=%02X %s", t.proto, t.ptype, h);
            }
            op2_asm_record(&c->as, &t, rx_emit, c);
        } else {
            lg("RX rec for closed proto %u type=%02X (dropped)", t.proto, t.ptype);
        }
    }
}

static DWORD WINAPI reader_main(LPVOID arg)
{
    unsigned char buf[4096];
    OVERLAPPED ov;
    (void)arg;
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    while (!g_stop) {
        DWORD n = 0;
        BOOL r;
        ResetEvent(ov.hEvent);
        r = ReadFile(g_port, buf, sizeof(buf), &n, &ov);
        if (!r) {
            DWORD e = GetLastError();
            if (e == ERROR_IO_PENDING) {
                WaitForSingleObject(ov.hEvent, INFINITE);
                r = GetOverlappedResult(g_port, &ov, &n, FALSE);
                if (!r) e = GetLastError();
            }
            if (!r) {
                if (g_stop) break;
                if (e == ERROR_OPERATION_ABORTED) continue;
                lg("reader: ReadFile err=%lu -> device lost", e);
                EnterCriticalSection(&g_rx);
                g_dead = 1;
                WakeAllConditionVariable(&g_cv);
                LeaveCriticalSection(&g_rx);
                break;
            }
        }
        if (n) {
            EnterCriticalSection(&g_rx);
            if (op2_stream_push(&g_stream, buf, n) != n) lg("reader: stream overflow");
            rx_dispatch();
            WakeAllConditionVariable(&g_cv);
            LeaveCriticalSection(&g_rx);
        }
    }
    CloseHandle(ov.hEvent);
    FreeLibraryAndExitThread(g_self, 0);
    return 0;
}

static int port_open(const char *com)
{
    char path[64];
    DCB dcb;
    COMMTIMEOUTS to;
    snprintf(path, sizeof(path), "\\\\.\\%s", com);
    g_port = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (g_port == INVALID_HANDLE_VALUE) return 0;
    memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    GetCommState(g_port, &dcb);
    dcb.BaudRate = 115200; dcb.ByteSize = 8; dcb.Parity = NOPARITY; dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE; dcb.fDtrControl = DTR_CONTROL_ENABLE; dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fOutxCtsFlow = dcb.fOutxDsrFlow = dcb.fOutX = dcb.fInX = dcb.fNull = dcb.fAbortOnError = FALSE;
    SetCommState(g_port, &dcb);
    SetupComm(g_port, 65536, 65536);
    /* return as soon as any byte is available, else after 20 ms */
    to.ReadIntervalTimeout = MAXDWORD; to.ReadTotalTimeoutMultiplier = MAXDWORD;
    to.ReadTotalTimeoutConstant = 20; to.WriteTotalTimeoutMultiplier = 0; to.WriteTotalTimeoutConstant = 3000;
    SetCommTimeouts(g_port, &to);
    EscapeCommFunction(g_port, SETDTR);
    EscapeCommFunction(g_port, SETRTS);
    PurgeComm(g_port, PURGE_RXCLEAR | PURGE_TXCLEAR);
    return 1;
}

/* --------------------------------------------------------------- commands */

/* Send "<cmd> <seq>\r\n" + optional raw body; wait for the reply carrying seq
 * (or an 'ari' line when want_i). Caller holds g_api. */
static long command(op2_token *rep, DWORD timeout_ms, int want_i, const void *body, size_t blen,
                    const char *fmt, ...)
{
    char line[OP2_LINE_MAX];
    unsigned char out[OP2_LINE_MAX + PM_DATA_LEN];
    unsigned seq;
    unsigned long since;
    int n;
    va_list ap;
    DWORD t0 = GetTickCount();
    long rc = ERR_TIMEOUT;
    int replied = 0;

    if (g_port == INVALID_HANDLE_VALUE || g_dead) return fail(ERR_DEVICE_NOT_CONNECTED, "cable not connected");
    if (++g_seq > 0xFFFF) g_seq = 1;
    seq = g_seq;
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line) - 16, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof(line) - 16) return fail(ERR_FAILED, "command too long");
    if (!want_i) n += snprintf(line + n, sizeof(line) - n, " %u", seq);
    if (g_log) {
        char h[120] = "";
        if (blen) hex(h, sizeof(h), body, blen);
        lg("TX %s%s%s", line, blen ? " + " : "", h);
    }
    memcpy(out, line, n);
    out[n++] = '\r'; out[n++] = '\n';
    if (blen) { memcpy(out + n, body, blen); n += (int)blen; }

    EnterCriticalSection(&g_rx);
    since = g_rep_count;
    LeaveCriticalSection(&g_rx);
    if (!port_write(out, (DWORD)n)) return fail(ERR_DEVICE_NOT_CONNECTED, "write to %s failed", g_com);

    EnterCriticalSection(&g_rx);
    for (;;) {
        unsigned long g;
        int found = 0;
        DWORD el = GetTickCount() - t0;
        for (g = since + 1; g <= g_rep_count; g++) {
            op2_token *r = &g_rep[(g - 1) % REPLY_RING];
            if (g_rep_gen[(g - 1) % REPLY_RING] != g) continue;      /* overwritten */
            if (want_i ? r->type == 'i'
                       : (r->type != 'i' && r->nargs >= 1 && r->args[r->nargs - 1] == seq)) {
                if (rep) *rep = *r;
                lg("RX %s", r->text);
                rc = (r->type == 'e') ? (r->nargs >= 2 ? (long)r->args[0] : ERR_FAILED) : STATUS_NOERROR;
                found = 1;
                replied = 1;
                break;
            }
        }
        if (found) break;
        if (g_dead) { rc = ERR_DEVICE_NOT_CONNECTED; break; }
        if (el >= timeout_ms) { lg("   timeout waiting seq %u", seq); break; }
        SleepConditionVariableCS(&g_cv, &g_rx, timeout_ms - el);
    }
    LeaveCriticalSection(&g_rx);
    if (rc == ERR_TIMEOUT && !replied) return fail(ERR_TIMEOUT, "no reply from cable");
    if (rc == ERR_DEVICE_NOT_CONNECTED) return fail(rc, "cable disconnected");
    if (rc != STATUS_NOERROR) return fail(rc, "cable reported error %ld (%s)", rc,
                                          rc == ERR_TIMEOUT ? "no ACK/response on the bus" : "see J2534 code");
    return STATUS_NOERROR;
}

static channel_t *chan(uint32_t id)
{
    if (id >= MAX_PROTO || !g_ch[id].in_use) return NULL;
    return &g_ch[id];
}

/* --------------------------------------------------------- device lifecycle */

static void close_all(void)
{
    int i;
    InterlockedExchange(&g_stop, 1);
    if (g_ticker) { WaitForSingleObject(g_ticker, INFINITE); CloseHandle(g_ticker); g_ticker = NULL; }
    if (g_port != INVALID_HANDLE_VALUE) CancelIoEx(g_port, NULL);
    if (g_reader) { WaitForSingleObject(g_reader, 2000); CloseHandle(g_reader); g_reader = NULL; }
    if (g_port != INVALID_HANDLE_VALUE) { CloseHandle(g_port); g_port = INVALID_HANDLE_VALUE; }
    /* ReadMsgs runs on the application's own threads and touches the queues
     * under g_rx only: tear down under g_rx and wake any blocked reader. */
    EnterCriticalSection(&g_rx);
    g_open = 0;
    for (i = 0; i < MAX_PROTO; i++) { free(g_ch[i].q); memset(&g_ch[i], 0, sizeof(g_ch[i])); }
    memset(g_per, 0, sizeof(g_per));
    WakeAllConditionVariable(&g_cv);
    LeaveCriticalSection(&g_rx);
}

static DWORD WINAPI ticker_main(LPVOID arg);

/* Worker threads hold their own module reference and leave through
 * FreeLibraryAndExitThread: a host that FreeLibrary()s us without
 * PassThruClose leaks the threads instead of executing unmapped code. */
static HANDLE spawn(LPTHREAD_START_ROUTINE fn)
{
    HMODULE pin;
    HANDLE t;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCSTR)(void *)fn, &pin)) return NULL;
    t = CreateThread(NULL, 0, fn, NULL, 0, NULL);
    if (!t) FreeLibrary(pin);
    return t;
}

API PassThruOpen(void *pName, uint32_t *pDeviceID)
{
    long rc;
    const char *want = (const char *)pName;
    const char *env = getenv("OP2_COM");
    op2_token r;
    init_once();
    log_open();
    EnterCriticalSection(&g_api);
    lg("PassThruOpen(name=%s)", want ? want : "(null)");
    if (!pDeviceID) { rc = fail(ERR_NULL_PARAMETER, "pDeviceID is NULL"); goto out; }
    if (g_open) { rc = fail(ERR_DEVICE_IN_USE, "already open"); goto out; }

    g_com[0] = 0;
    if (want && _strnicmp(want, "COM", 3) == 0) snprintf(g_com, sizeof(g_com), "%s", want);
    else if (env && *env) snprintf(g_com, sizeof(g_com), "%s", env);
    else if (!find_port(g_com, sizeof(g_com))) {
        rc = fail(ERR_DEVICE_NOT_CONNECTED, "OpenPort 2.0 not found (USB 0403:CC4D/CC4C on a COM port)");
        goto out;
    }
    if (!port_open(g_com)) {
        DWORD e = GetLastError();
        rc = fail(e == ERROR_ACCESS_DENIED ? ERR_DEVICE_IN_USE : ERR_DEVICE_NOT_CONNECTED,
                  "cannot open %s (err %lu)", g_com, e);
        goto out;
    }
    lg("   port %s opened", g_com);
    op2_stream_init(&g_stream);
    g_rep_count = 0;
    memset(g_rep_gen, 0, sizeof(g_rep_gen));
    g_dead = 0;
    g_seq = 0;
    InterlockedExchange(&g_stop, 0);
    g_reader = spawn(reader_main);
    SetThreadPriority(g_reader, THREAD_PRIORITY_ABOVE_NORMAL);
    port_write("\r\n", 2);
    Sleep(50);

    rc = command(&r, 1500, 1, NULL, 0, "ati");
    if (rc != STATUS_NOERROR) {
        rc = command(&r, 1500, 1, NULL, 0, "ati");      /* first line after a reset can be lost */
    }
    if (rc != STATUS_NOERROR) {
        close_all();
        rc = fail(ERR_DEVICE_NOT_CONNECTED, "%s does not answer as an OpenPort 2.0", g_com);
        goto out;
    }
    {
        const char *c = strrchr(r.text, ':');
        snprintf(g_fw, sizeof(g_fw), "%s", c ? c + 1 + (c[1] == ' ') : r.text);
    }
    command(NULL, 1500, 0, NULL, 0, "ata");             /* drop channels left by a crashed host */
    g_open = 1;
    g_ticker = spawn(ticker_main);
    *pDeviceID = DEVICE_ID;
    lg("   firmware %s, DeviceID=%u", g_fw, DEVICE_ID);
    rc = ok();
out:
    LeaveCriticalSection(&g_api);
    return rc;
}

API PassThruClose(uint32_t DeviceID)
{
    long rc;
    init_once();
    EnterCriticalSection(&g_api);
    lg("PassThruClose(%u)", DeviceID);
    if (!g_open) { rc = fail(ERR_DEVICE_NOT_CONNECTED, "not open"); goto out; }
    if (DeviceID != DEVICE_ID) { rc = fail(ERR_INVALID_DEVICE_ID, "bad DeviceID"); goto out; }
    command(NULL, 1000, 0, NULL, 0, "ata");
    close_all();
    rc = ok();
out:
    LeaveCriticalSection(&g_api);
    return rc;
}

API PassThruConnect(uint32_t DeviceID, uint32_t ProtocolID, uint32_t Flags, uint32_t BaudRate,
                    uint32_t *pChannelID)
{
    long rc;
    int used = 0, i;
    uint32_t slot;
    channel_t *c;
    init_once();
    EnterCriticalSection(&g_api);
    lg("PassThruConnect(dev=%u proto=%u flags=%08X baud=%u)", DeviceID, ProtocolID, Flags, BaudRate);
    if (!g_open) { rc = fail(ERR_DEVICE_NOT_CONNECTED, "not open"); goto out; }
    if (DeviceID != DEVICE_ID) { rc = fail(ERR_INVALID_DEVICE_ID, "bad DeviceID"); goto out; }
    if (!pChannelID) { rc = fail(ERR_NULL_PARAMETER, "pChannelID is NULL"); goto out; }
    if (ProtocolID != CAN && ProtocolID != ISO15765 && ProtocolID != ISO9141 && ProtocolID != ISO14230) {
        rc = fail(ERR_INVALID_PROTOCOL_ID, "protocol %u not supported by OpenPort 2.0", ProtocolID);
        goto out;
    }
    if (g_ch[ProtocolID].in_use) { rc = fail(ERR_CHANNEL_IN_USE, "protocol %u already connected", ProtocolID); goto out; }
    for (i = 0; i < MAX_PROTO; i++) used += g_ch[i].in_use;
    if (used >= MAX_OPEN) { rc = fail(ERR_EXCEEDED_LIMIT, "3 channels already open"); goto out; }
    /* firmware slot = lowest free */
    for (slot = 0; slot < MAX_OPEN; slot++) {
        int taken = 0;
        for (i = 0; i < MAX_PROTO; i++) if (g_ch[i].in_use && g_ch[i].slot == slot) taken = 1;
        if (!taken) break;
    }
    c = &g_ch[ProtocolID];
    memset(c, 0, sizeof(*c));
    c->q = (PASSTHRU_MSG *)calloc(RXQ_CAP, sizeof(PASSTHRU_MSG));
    if (!c->q) { rc = fail(ERR_FAILED, "out of memory"); goto out; }
    /* mark in use before the command so early records are queued */
    EnterCriticalSection(&g_rx);
    c->in_use = 1; c->proto = ProtocolID; c->flags = Flags; c->baud = BaudRate; c->slot = slot;
    LeaveCriticalSection(&g_rx);
    rc = command(NULL, 3000, 0, NULL, 0, "ato%u %u %u %u", ProtocolID, Flags, BaudRate, slot);
    if (rc != STATUS_NOERROR) {
        EnterCriticalSection(&g_rx);
        free(c->q); memset(c, 0, sizeof(*c));
        LeaveCriticalSection(&g_rx);
        goto out;
    }
    *pChannelID = ProtocolID;
    lg("   -> ChannelID=%u slot=%u", ProtocolID, slot);
    rc = ok();
out:
    LeaveCriticalSection(&g_api);
    return rc;
}

API PassThruDisconnect(uint32_t ChannelID)
{
    long rc;
    channel_t *c;
    int i;
    init_once();
    EnterCriticalSection(&g_api);
    lg("PassThruDisconnect(%u)", ChannelID);
    if (!g_open) { rc = fail(ERR_DEVICE_NOT_CONNECTED, "not open"); goto out; }
    if (!(c = chan(ChannelID))) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); goto out; }
    for (i = 0; i < MAX_PERIODIC; i++) if (g_per[i].chan == ChannelID) g_per[i].in_use = 0;
    rc = command(NULL, 2000, 0, NULL, 0, "atc%u", ChannelID);
    EnterCriticalSection(&g_rx);
    free(c->q);
    memset(c, 0, sizeof(*c));
    WakeAllConditionVariable(&g_cv);         /* readers blocked on this channel return now */
    LeaveCriticalSection(&g_rx);
    if (rc == STATUS_NOERROR) rc = ok();
out:
    LeaveCriticalSection(&g_api);
    return rc;
}

/* ------------------------------------------------------------------ RX / TX */

API PassThruReadMsgs(uint32_t ChannelID, PASSTHRU_MSG *pMsg, uint32_t *pNumMsgs, uint32_t Timeout)
{
    uint32_t want, got = 0;
    DWORD t0 = GetTickCount();
    long rc;
    init_once();
    if (!pMsg || !pNumMsgs) return fail(ERR_NULL_PARAMETER, "NULL parameter");
    want = *pNumMsgs;
    *pNumMsgs = 0;
    EnterCriticalSection(&g_rx);
    if (!g_open) { LeaveCriticalSection(&g_rx); return fail(ERR_DEVICE_NOT_CONNECTED, "not open"); }
    for (;;) {
        channel_t *c;
        DWORD el;
        if (!g_open) { LeaveCriticalSection(&g_rx); *pNumMsgs = got; return fail(ERR_DEVICE_NOT_CONNECTED, "device closed"); }
        c = chan(ChannelID);
        if (!c) { LeaveCriticalSection(&g_rx); *pNumMsgs = got; return fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); }
        while (got < want && c->qcount) {
            pMsg[got++] = c->q[c->qhead];
            c->qhead = (c->qhead + 1) % RXQ_CAP;
            c->qcount--;
        }
        if (got >= want || Timeout == 0 || g_dead) break;
        el = GetTickCount() - t0;
        if (el >= Timeout) break;
        SleepConditionVariableCS(&g_cv, &g_rx, Timeout - el);
    }
    LeaveCriticalSection(&g_rx);
    *pNumMsgs = got;
    if (got || Timeout) {
        uint32_t i;
        static volatile LONG quiet;
        if (got) {
            if (quiet) { lg("   (%ld empty polls)", quiet); InterlockedExchange(&quiet, 0); }
            lg("PassThruReadMsgs(ch=%u want=%u to=%u) -> %u", ChannelID, want, Timeout, got);
            for (i = 0; i < got; i++) lgmsg("rx", &pMsg[i]);
        } else if (InterlockedIncrement(&quiet) <= 3) {
            lg("PassThruReadMsgs(ch=%u want=%u to=%u) -> 0 (timeout)", ChannelID, want, Timeout);
        }
    }
    if (g_dead) return fail(ERR_DEVICE_NOT_CONNECTED, "cable disconnected");
    /* Nothing read -> ERR_BUFFER_EMPTY, whatever the Timeout (roffe/Tactrix).
     * FORScan drains the queue after each response and treats ERR_TIMEOUT as a
     * read failure ("Error on reading message, code: 9" -> "Unable to find PCM"),
     * observed on a real vehicle. Partial read after a timeout -> ERR_TIMEOUT. */
    if (got == 0) { g_lasterr[0] = 0; return ERR_BUFFER_EMPTY; }
    if (got < want && Timeout) { g_lasterr[0] = 0; return ERR_TIMEOUT; }
    rc = ok();
    return rc;
}

static long write_one(channel_t *c, const PASSTHRU_MSG *m, uint32_t Timeout)
{
    /* The cable acknowledges att only once the message is on the bus; the
     * firmware rejects a zero timeout. For a non-blocking ISO15765 write allow
     * a full N_Bs (1 s) for the receiver's flow control. */
    uint32_t dev_ms = Timeout ? Timeout : (c->proto == ISO15765 ? 1000u : 100u);
    return command(NULL, dev_ms + 1000, 0, m->Data, m->DataSize,
                   "att%u %u %u %u", c->proto, m->DataSize, m->TxFlags, dev_ms * 1000u);
}

API PassThruWriteMsgs(uint32_t ChannelID, PASSTHRU_MSG *pMsg, uint32_t *pNumMsgs, uint32_t Timeout)
{
    long rc = STATUS_NOERROR;
    uint32_t i, n, sent = 0;
    channel_t *c;
    init_once();
    if (!pMsg || !pNumMsgs) return fail(ERR_NULL_PARAMETER, "NULL parameter");
    EnterCriticalSection(&g_api);
    n = *pNumMsgs;
    lg("PassThruWriteMsgs(ch=%u n=%u to=%u)", ChannelID, n, Timeout);
    if (!g_open) { rc = fail(ERR_DEVICE_NOT_CONNECTED, "not open"); goto out; }
    if (!(c = chan(ChannelID))) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); goto out; }
    for (i = 0; i < n; i++) {
        lgmsg("tx", &pMsg[i]);
        if (pMsg[i].ProtocolID != c->proto) { rc = fail(ERR_MSG_PROTOCOL_ID, "msg protocol %u != channel", pMsg[i].ProtocolID); break; }
        if (pMsg[i].DataSize == 0 || pMsg[i].DataSize > PM_DATA_LEN) { rc = fail(ERR_INVALID_MSG, "DataSize %u", pMsg[i].DataSize); break; }
        if ((c->proto == CAN || c->proto == ISO15765) && pMsg[i].DataSize < 4) { rc = fail(ERR_INVALID_MSG, "CAN msg < 4 bytes"); break; }
        if (c->proto == CAN && pMsg[i].DataSize > 12) { rc = fail(ERR_INVALID_MSG, "CAN frame > 8 data bytes"); break; }
        rc = write_one(c, &pMsg[i], Timeout);
        if (rc != STATUS_NOERROR) break;
        sent++;
    }
    if (rc == STATUS_NOERROR) rc = ok();
out:
    *pNumMsgs = sent;
    LeaveCriticalSection(&g_api);
    return rc;
}

/* Periodic messages are scheduled in the DLL (the firmware's own periodic
 * command layout is unconfirmed). Resolution ~5 ms, ample for tester-present. */
static DWORD WINAPI ticker_main(LPVOID arg)
{
    (void)arg;
    while (!g_stop) {
        int i;
        DWORD now = GetTickCount();
        for (i = 0; i < MAX_PERIODIC && !g_stop; i++) {
            if (!g_per[i].in_use || (LONG)(now - g_per[i].next_due) < 0) continue;
            /* never block on g_api: close_all() holds it while joining this thread */
            if (!TryEnterCriticalSection(&g_api)) continue;
            if (g_per[i].in_use && !g_stop) {
                channel_t *c = chan(g_per[i].chan);
                g_per[i].next_due = now + g_per[i].interval;
                if (c) {
                    char keep[sizeof(g_lasterr)];
                    memcpy(keep, g_lasterr, sizeof(keep));
                    lg("periodic #%d", i + 1);
                    write_one(c, &g_per[i].msg, 0);
                    memcpy(g_lasterr, keep, sizeof(keep));   /* GetLastError reports the app's calls only */
                }
            }
            LeaveCriticalSection(&g_api);
        }
        Sleep(5);
    }
    FreeLibraryAndExitThread(g_self, 0);
    return 0;
}

API PassThruStartPeriodicMsg(uint32_t ChannelID, PASSTHRU_MSG *pMsg, uint32_t *pMsgID, uint32_t TimeInterval)
{
    long rc;
    int i;
    channel_t *c;
    init_once();
    EnterCriticalSection(&g_api);
    lg("PassThruStartPeriodicMsg(ch=%u interval=%u)", ChannelID, TimeInterval);
    lgmsg("per", pMsg);
    if (!g_open) { rc = fail(ERR_DEVICE_NOT_CONNECTED, "not open"); goto out; }
    if (!(c = chan(ChannelID))) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); goto out; }
    if (!pMsg || !pMsgID) { rc = fail(ERR_NULL_PARAMETER, "NULL parameter"); goto out; }
    if (TimeInterval < 5 || TimeInterval > 65535) { rc = fail(ERR_INVALID_TIME_INTERVAL, "interval %u", TimeInterval); goto out; }
    if (pMsg->ProtocolID != c->proto) { rc = fail(ERR_MSG_PROTOCOL_ID, "msg protocol != channel"); goto out; }
    if (pMsg->DataSize < 4 || pMsg->DataSize > 12) { rc = fail(ERR_INVALID_MSG, "periodic DataSize %u (4..12)", pMsg->DataSize); goto out; }
    for (i = 0; i < MAX_PERIODIC && g_per[i].in_use; i++) ;
    if (i == MAX_PERIODIC) { rc = fail(ERR_EXCEEDED_LIMIT, "10 periodic messages max"); goto out; }
    g_per[i].msg = *pMsg;
    g_per[i].chan = ChannelID;
    g_per[i].interval = TimeInterval;
    g_per[i].next_due = GetTickCount();        /* first transmission immediately */
    g_per[i].in_use = 1;
    *pMsgID = (uint32_t)(i + 1);
    lg("   -> MsgID=%u", *pMsgID);
    rc = ok();
out:
    LeaveCriticalSection(&g_api);
    return rc;
}

API PassThruStopPeriodicMsg(uint32_t ChannelID, uint32_t MsgID)
{
    long rc;
    init_once();
    EnterCriticalSection(&g_api);
    lg("PassThruStopPeriodicMsg(ch=%u id=%u)", ChannelID, MsgID);
    if (!chan(ChannelID)) rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID);
    else if (MsgID < 1 || MsgID > MAX_PERIODIC || !g_per[MsgID - 1].in_use || g_per[MsgID - 1].chan != ChannelID)
        rc = fail(ERR_INVALID_MSG_ID, "bad MsgID %u", MsgID);
    else { g_per[MsgID - 1].in_use = 0; rc = ok(); }
    LeaveCriticalSection(&g_api);
    return rc;
}

/* ------------------------------------------------------------------ filters */

API PassThruStartMsgFilter(uint32_t ChannelID, uint32_t FilterType, PASSTHRU_MSG *pMaskMsg,
                           PASSTHRU_MSG *pPatternMsg, PASSTHRU_MSG *pFlowControlMsg, uint32_t *pFilterID)
{
    long rc;
    channel_t *c;
    int i;
    unsigned char body[36];
    size_t n, bl = 0;
    op2_token r;
    init_once();
    EnterCriticalSection(&g_api);
    lg("PassThruStartMsgFilter(ch=%u type=%u)", ChannelID, FilterType);
    lgmsg("mask", pMaskMsg); lgmsg("patt", pPatternMsg); lgmsg("flow", pFlowControlMsg);
    if (!g_open) { rc = fail(ERR_DEVICE_NOT_CONNECTED, "not open"); goto out; }
    if (!(c = chan(ChannelID))) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); goto out; }
    if (!pMaskMsg || !pPatternMsg || !pFilterID) { rc = fail(ERR_NULL_PARAMETER, "NULL parameter"); goto out; }
    if (FilterType < PASS_FILTER || FilterType > FLOW_CONTROL_FILTER) { rc = fail(ERR_FAILED, "filter type %u", FilterType); goto out; }
    if (FilterType == FLOW_CONTROL_FILTER && c->proto != ISO15765) { rc = fail(ERR_INVALID_MSG, "flow control filter on non-ISO15765"); goto out; }
    if (c->proto == ISO15765 && FilterType != FLOW_CONTROL_FILTER) {
        /* J2534: ISO15765 channels accept flow-control filters only; tolerate
         * pass/block as the cable does, but log it. */
        lg("   note: non-flow-control filter on ISO15765");
    }
    if (FilterType == FLOW_CONTROL_FILTER && !pFlowControlMsg) { rc = fail(ERR_NULL_PARAMETER, "flow control msg NULL"); goto out; }
    if (FilterType != FLOW_CONTROL_FILTER && pFlowControlMsg) pFlowControlMsg = NULL;
    n = pMaskMsg->DataSize;
    if (n == 0 || n > 12 || pPatternMsg->DataSize != n || (pFlowControlMsg && pFlowControlMsg->DataSize != n)) {
        rc = fail(ERR_INVALID_MSG, "mask/pattern/flow sizes %u/%u/%u", pMaskMsg->DataSize, pPatternMsg->DataSize,
                  pFlowControlMsg ? pFlowControlMsg->DataSize : 0);
        goto out;
    }
    for (i = 0; i < MAX_FILTERS && c->filt[i].in_use; i++) ;
    if (i == MAX_FILTERS) { rc = fail(ERR_EXCEEDED_LIMIT, "filter table full"); goto out; }
    memcpy(body + bl, pMaskMsg->Data, n); bl += n;
    memcpy(body + bl, pPatternMsg->Data, n); bl += n;
    if (pFlowControlMsg) { memcpy(body + bl, pFlowControlMsg->Data, n); bl += n; }
    rc = command(&r, 2000, 0, body, bl, "atf%u %u %u %u", c->proto, FilterType, pMaskMsg->TxFlags, (unsigned)n);
    if (rc != STATUS_NOERROR) goto out;
    /* reply "arf<proto> <id> <seq>" */
    c->filt[i].in_use = 1;
    c->filt[i].dev_id = (r.type == 'f' && r.nargs >= 3) ? r.args[1] : (uint32_t)i;
    *pFilterID = (uint32_t)(i + 1);
    lg("   -> FilterID=%u (cable id %u)", *pFilterID, c->filt[i].dev_id);
    rc = ok();
out:
    LeaveCriticalSection(&g_api);
    return rc;
}

static long stop_filter(channel_t *c, int i)
{
    long rc = command(NULL, 2000, 0, NULL, 0, "atk%u %u", c->proto, c->filt[i].dev_id);
    c->filt[i].in_use = 0;
    return rc;
}

API PassThruStopMsgFilter(uint32_t ChannelID, uint32_t FilterID)
{
    long rc;
    channel_t *c;
    init_once();
    EnterCriticalSection(&g_api);
    lg("PassThruStopMsgFilter(ch=%u id=%u)", ChannelID, FilterID);
    if (!g_open) { rc = fail(ERR_DEVICE_NOT_CONNECTED, "not open"); goto out; }
    if (!(c = chan(ChannelID))) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); goto out; }
    if (FilterID < 1 || FilterID > MAX_FILTERS || !c->filt[FilterID - 1].in_use) { rc = fail(ERR_INVALID_FILTER_ID, "bad FilterID %u", FilterID); goto out; }
    rc = stop_filter(c, (int)FilterID - 1);
    if (rc == STATUS_NOERROR) rc = ok();
out:
    LeaveCriticalSection(&g_api);
    return rc;
}

/* ------------------------------------------------------------------- misc */

API PassThruSetProgrammingVoltage(uint32_t DeviceID, uint32_t PinNumber, uint32_t Voltage)
{
    long rc;
    init_once();
    EnterCriticalSection(&g_api);
    lg("PassThruSetProgrammingVoltage(dev=%u pin=%u mv=%u)", DeviceID, PinNumber, Voltage);
    /* Diagnostics never need programming voltage; refuse rather than drive a pin. */
    rc = fail(ERR_NOT_SUPPORTED, "programming voltage not supported by op2serial32");
    LeaveCriticalSection(&g_api);
    return rc;
}

API PassThruReadVersion(uint32_t DeviceID, char *pFirmwareVersion, char *pDllVersion, char *pApiVersion)
{
    init_once();
    lg("PassThruReadVersion(%u) fw=%s", DeviceID, g_fw);
    if (!pFirmwareVersion || !pDllVersion || !pApiVersion) return fail(ERR_NULL_PARAMETER, "NULL parameter");
    if (!g_open) return fail(ERR_DEVICE_NOT_CONNECTED, "not open");
    snprintf(pFirmwareVersion, 80, "%.79s", g_fw);
    snprintf(pDllVersion, 80, "%s", DLL_VERSION);
    snprintf(pApiVersion, 80, "%s", API_VERSION);
    return ok();
}

API PassThruGetLastError(char *pErrorDescription)
{
    if (!pErrorDescription) return ERR_NULL_PARAMETER;
    snprintf(pErrorDescription, 80, "%s", g_lasterr);
    return STATUS_NOERROR;
}

static long get_config(channel_t *c, SCONFIG *s)
{
    op2_token r;
    long rc = command(&r, 2000, 0, NULL, 0, "atg%u %u", c->proto, s->Parameter);
    if (rc != STATUS_NOERROR) return rc;
    if (r.type != 'g' || r.nargs < 4) return fail(ERR_FAILED, "bad reply %s", r.text);
    s->Value = r.args[2];   /* arg<proto> <param> <value> <seq> */
    lg("   param %u = %u", s->Parameter, s->Value);
    return STATUS_NOERROR;
}

API PassThruIoctl(uint32_t ChannelID, uint32_t IoctlID, void *pInput, void *pOutput)
{
    long rc = STATUS_NOERROR;
    channel_t *c = NULL;
    uint32_t i;
    op2_token r;
    init_once();
    EnterCriticalSection(&g_api);
    lg("PassThruIoctl(ch=%u ioctl=0x%02X)", ChannelID, IoctlID);
    if (!g_open) { rc = fail(ERR_DEVICE_NOT_CONNECTED, "not open"); goto out; }

    switch (IoctlID) {
    case READ_VBATT:
    case READ_PROG_VOLTAGE:
        if (!pOutput) { rc = fail(ERR_NULL_PARAMETER, "pOutput NULL"); break; }
        rc = command(&r, 2000, 0, NULL, 0, "atr %u", IoctlID == READ_VBATT ? 16u : 17u);
        if (rc != STATUS_NOERROR) break;
        if (r.type != 'r' || r.nargs < 3) { rc = fail(ERR_FAILED, "bad reply %s", r.text); break; }
        *(uint32_t *)pOutput = r.args[1];    /* arr <pin> <mV> <seq> */
        lg("   %u mV", r.args[1]);
        break;

    case GET_CONFIG:
    case SET_CONFIG: {
        SCONFIG_LIST *l = (SCONFIG_LIST *)pInput;
        if (!(c = chan(ChannelID))) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); break; }
        if (!l || (l->NumOfParams && !l->ConfigPtr)) { rc = fail(ERR_NULL_PARAMETER, "pInput NULL"); break; }
        for (i = 0; i < l->NumOfParams && rc == STATUS_NOERROR; i++) {
            SCONFIG *s = &l->ConfigPtr[i];
            if (IoctlID == GET_CONFIG) rc = get_config(c, s);
            else {
                lg("   set param %u = %u", s->Parameter, s->Value);
                rc = command(NULL, 2000, 0, NULL, 0, "ats%u %u %u", c->proto, s->Parameter, s->Value);
            }
        }
        break;
    }

    case CLEAR_TX_BUFFER:
        if (!chan(ChannelID)) rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID);
        break;                              /* writes are synchronous: nothing pending */

    case CLEAR_RX_BUFFER:
        if (!(c = chan(ChannelID))) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); break; }
        EnterCriticalSection(&g_rx);
        c->qhead = c->qcount = 0;
        op2_asm_reset(&c->as);
        LeaveCriticalSection(&g_rx);
        break;

    case CLEAR_PERIODIC_MSGS:
        if (!chan(ChannelID)) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); break; }
        for (i = 0; i < MAX_PERIODIC; i++) if (g_per[i].chan == ChannelID) g_per[i].in_use = 0;
        break;

    case CLEAR_MSG_FILTERS:
        if (!(c = chan(ChannelID))) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); break; }
        for (i = 0; i < MAX_FILTERS; i++)
            if (c->filt[i].in_use) { long r2 = stop_filter(c, (int)i); if (r2 != STATUS_NOERROR) rc = r2; }
        break;

    case FAST_INIT: {
        PASSTHRU_MSG *in = (PASSTHRU_MSG *)pInput, *outm = (PASSTHRU_MSG *)pOutput;
        DWORD t0;
        if (!(c = chan(ChannelID))) { rc = fail(ERR_INVALID_CHANNEL_ID, "bad ChannelID %u", ChannelID); break; }
        if (c->proto != ISO14230) { rc = fail(ERR_INVALID_IOCTL_ID, "FAST_INIT needs ISO14230"); break; }
        if (!in || !outm || in->DataSize == 0 || in->DataSize > 255) { rc = fail(ERR_NULL_PARAMETER, "bad FAST_INIT msg"); break; }
        lgmsg("fi", in);
        EnterCriticalSection(&g_rx);
        c->qhead = c->qcount = 0;            /* a stale message must not pass for the response */
        LeaveCriticalSection(&g_rx);
        rc = command(&r, 2000, 0, in->Data, in->DataSize, "aty%u %u 0", c->proto, in->DataSize);
        if (rc != STATUS_NOERROR) break;
        /* the response arrives as a normal K-line message on the channel */
        t0 = GetTickCount();
        EnterCriticalSection(&g_rx);
        while (!c->qcount && GetTickCount() - t0 < 1000) SleepConditionVariableCS(&g_cv, &g_rx, 100);
        if (c->qcount) {
            *outm = c->q[c->qhead];
            c->qhead = (c->qhead + 1) % RXQ_CAP;
            c->qcount--;
        } else rc = ERR_TIMEOUT;
        LeaveCriticalSection(&g_rx);
        if (rc != STATUS_NOERROR) rc = fail(rc, "no FAST_INIT response");
        else lgmsg("fi-resp", outm);
        break;
    }

    case FIVE_BAUD_INIT:
    case CLEAR_FUNCT_MSG_LOOKUP_TABLE:
    case ADD_TO_FUNCT_MSG_LOOKUP_TABLE:
    case DELETE_FROM_FUNCT_MSG_LOOKUP_TABLE:
        rc = fail(ERR_NOT_SUPPORTED, "ioctl 0x%02X not supported", IoctlID);
        break;

    default:
        rc = fail(ERR_INVALID_IOCTL_ID, "unknown ioctl 0x%X", IoctlID);
        break;
    }
    if (rc == STATUS_NOERROR) rc = ok();
out:
    LeaveCriticalSection(&g_api);
    return rc;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID reserved)
{
    (void)h; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) { g_self = h; DisableThreadLibraryCalls(h); }
    return TRUE;
}
