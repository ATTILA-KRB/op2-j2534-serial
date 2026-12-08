/* j2534test - drives any J2534 04.04 DLL the way a diagnostic tool does.
 *   j2534test.exe [dll-path|--registry] [--vin]
 * Default: bench sequence (no bus traffic). --vin: OBD mode 09 PID 02 request
 * to the engine ECU on HS-CAN 500k (read-only, ignition on). */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../src/j2534.h"

typedef long (__stdcall *tOpen)(void *, uint32_t *);
typedef long (__stdcall *tClose)(uint32_t);
typedef long (__stdcall *tConnect)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *);
typedef long (__stdcall *tDisconnect)(uint32_t);
typedef long (__stdcall *tRead)(uint32_t, PASSTHRU_MSG *, uint32_t *, uint32_t);
typedef long (__stdcall *tWrite)(uint32_t, PASSTHRU_MSG *, uint32_t *, uint32_t);
typedef long (__stdcall *tStartPer)(uint32_t, PASSTHRU_MSG *, uint32_t *, uint32_t);
typedef long (__stdcall *tStopPer)(uint32_t, uint32_t);
typedef long (__stdcall *tStartFilt)(uint32_t, uint32_t, PASSTHRU_MSG *, PASSTHRU_MSG *, PASSTHRU_MSG *, uint32_t *);
typedef long (__stdcall *tStopFilt)(uint32_t, uint32_t);
typedef long (__stdcall *tVer)(uint32_t, char *, char *, char *);
typedef long (__stdcall *tErr)(char *);
typedef long (__stdcall *tIoctl)(uint32_t, uint32_t, void *, void *);

static tErr pErr;
static tRead g_read;
static volatile LONG g_rch, g_rstop, g_reads, g_rerr;
static DWORD WINAPI reader_loop(LPVOID a)
{
    PASSTHRU_MSG m[4];
    (void)a;
    while (!g_rstop) {
        uint32_t n = 4;
        long rc = g_read((uint32_t)g_rch, m, &n, 50 + (GetTickCount() % 400));
        InterlockedIncrement(&g_reads);
        if (rc == ERR_DEVICE_NOT_CONNECTED || rc == ERR_INVALID_CHANNEL_ID) Sleep(1);
        if (rc != 0 && rc != ERR_TIMEOUT && rc != ERR_BUFFER_EMPTY && rc != ERR_INVALID_CHANNEL_ID &&
            rc != ERR_DEVICE_NOT_CONNECTED) InterlockedIncrement(&g_rerr);
    }
    return 0;
}
static int fails;
static void chk(const char *what, long rc, long want)
{
    char e[128] = "";
    if (rc != STATUS_NOERROR && pErr) pErr(e);
    printf("%-34s rc=%-3ld %s %s\n", what, rc, rc == want ? "OK" : "FAIL", e);
    if (rc != want) fails++;
}

static void set_can_id(PASSTHRU_MSG *m, uint32_t proto, uint32_t id)
{
    memset(m, 0, sizeof(*m));
    m->ProtocolID = proto;
    m->DataSize = 4;
    m->Data[0] = (unsigned char)(id >> 24); m->Data[1] = (unsigned char)(id >> 16);
    m->Data[2] = (unsigned char)(id >> 8);  m->Data[3] = (unsigned char)id;
}

int main(int argc, char **argv)
{
    char dll[MAX_PATH] = "op2serial32.dll", fw[80], dv[80], av[80];
    int vin = 0, i, stress = 0;
    HMODULE h;
    uint32_t dev, ch, fid, n, v, pid;
    PASSTHRU_MSG mask, patt, flow, msg, rx[8];
    SCONFIG cfg; SCONFIG_LIST cl;
    setvbuf(stdout, NULL, _IONBF, 0);
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--vin")) vin = 1;
        else if (!strcmp(argv[i], "--stress") && i + 1 < argc) stress = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--registry")) {
            HKEY k; DWORD sz = sizeof(dll);
            if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\PassThruSupport.04.04\\OpenPort 2.0 serial (op2serial32)",
                              0, KEY_READ | KEY_WOW64_32KEY, &k) != ERROR_SUCCESS) { printf("registry key missing\n"); return 2; }
            RegQueryValueExA(k, "FunctionLibrary", NULL, NULL, (BYTE *)dll, &sz);
            RegCloseKey(k);
        } else snprintf(dll, sizeof(dll), "%s", argv[i]);
    }
    printf("DLL: %s\n", dll);
    if (!(h = LoadLibraryA(dll))) { printf("LoadLibrary err=%lu\n", GetLastError()); return 2; }
#define GP(t, n) t n = (t)GetProcAddress(h, #n); if (!n) { printf("missing export %s\n", #n); return 3; }
    GP(tOpen, PassThruOpen) GP(tClose, PassThruClose) GP(tConnect, PassThruConnect)
    GP(tDisconnect, PassThruDisconnect) GP(tRead, PassThruReadMsgs) GP(tWrite, PassThruWriteMsgs)
    GP(tStartPer, PassThruStartPeriodicMsg) GP(tStopPer, PassThruStopPeriodicMsg)
    GP(tStartFilt, PassThruStartMsgFilter) GP(tStopFilt, PassThruStopMsgFilter)
    GP(tVer, PassThruReadVersion) GP(tErr, PassThruGetLastError) GP(tIoctl, PassThruIoctl)
    pErr = PassThruGetLastError;
    printf("14 exports resolved\n");
    if (stress) {
        /* concurrency: a reader thread hammers ReadMsgs while the main thread
         * opens/connects/closes with a periodic message running (ticker). */
        HANDLE th;
        int it, bad = 0;
        DWORD t0 = GetTickCount();
        g_read = PassThruReadMsgs;
        th = CreateThread(NULL, 0, reader_loop, NULL, 0, NULL);
        for (it = 0; it < stress; it++) {
            uint32_t mid;
            long rc = PassThruOpen(NULL, &dev);
            if (rc) { printf("iter %d Open rc=%ld\n", it, rc); bad++; Sleep(200); continue; }
            rc = PassThruConnect(dev, CAN, 0, 500000, &ch);
            if (!rc) {
                InterlockedExchange(&g_rch, (LONG)ch);
                set_can_id(&mask, CAN, 0); set_can_id(&patt, CAN, 0);
                PassThruStartMsgFilter(ch, PASS_FILTER, &mask, &patt, NULL, &fid);
                set_can_id(&msg, CAN, 0x7DF); msg.Data[4] = 0x02; msg.Data[5] = 0x3E; msg.Data[6] = 0x80; msg.DataSize = 12;
                PassThruStartPeriodicMsg(ch, &msg, &mid, 5 + it % 20);
                Sleep(it % 37);
            } else { printf("iter %d Connect rc=%ld\n", it, rc); bad++; }
            rc = PassThruClose(dev);
            if (rc) { printf("iter %d Close rc=%ld\n", it, rc); bad++; }
            if (it % 50 == 49) printf("   %d iterations, %ld reads, %lu ms\n", it + 1, g_reads, GetTickCount() - t0);
        }
        InterlockedExchange(&g_rstop, 1);
        WaitForSingleObject(th, 5000);
        printf("stress: %d iterations, %ld reads, %ld unexpected read rc, %d failed calls, %lu ms\n",
               stress, g_reads, g_rerr, bad, GetTickCount() - t0);
        printf(bad || g_rerr ? "STRESS FAILED\n" : "STRESS OK\n");
        return bad || g_rerr;
    }

    chk("PassThruOpen", PassThruOpen(NULL, &dev), 0);
    chk("PassThruReadVersion", PassThruReadVersion(dev, fw, dv, av), 0);
    printf("   fw=%s dll=%s api=%s\n", fw, dv, av);
    chk("READ_VBATT", PassThruIoctl(dev, READ_VBATT, NULL, &v), 0);
    printf("   VBATT=%u mV\n", v);
    chk("Connect ISO15765 500k", PassThruConnect(dev, ISO15765, 0, 500000, &ch), 0);
    cfg.Parameter = DATA_RATE; cfg.Value = 0; cl.NumOfParams = 1; cl.ConfigPtr = &cfg;
    chk("GET_CONFIG DATA_RATE", PassThruIoctl(ch, GET_CONFIG, &cl, NULL), 0);
    printf("   DATA_RATE=%u\n", cfg.Value);
    cfg.Parameter = LOOPBACK; cfg.Value = 0;
    chk("SET_CONFIG LOOPBACK=0", PassThruIoctl(ch, SET_CONFIG, &cl, NULL), 0);
    set_can_id(&mask, ISO15765, 0xFFFFFFFF);
    set_can_id(&patt, ISO15765, 0x7E8);
    set_can_id(&flow, ISO15765, 0x7E0);
    chk("FLOW_CONTROL 7E0/7E8", PassThruStartMsgFilter(ch, FLOW_CONTROL_FILTER, &mask, &patt, &flow, &fid), 0);
    printf("   FilterID=%u\n", fid);
    chk("CLEAR_RX_BUFFER", PassThruIoctl(ch, CLEAR_RX_BUFFER, NULL, NULL), 0);
    n = 1;
    chk("ReadMsgs (empty, 0 ms)", PassThruReadMsgs(ch, rx, &n, 0), ERR_BUFFER_EMPTY);

    if (vin) {
        uint32_t t0 = GetTickCount(), k;
        set_can_id(&msg, ISO15765, 0x7E0);
        msg.TxFlags = ISO15765_FRAME_PAD;
        msg.Data[4] = 0x09; msg.Data[5] = 0x02; msg.DataSize = 6;
        n = 1;
        chk("WriteMsgs 09 02 -> 7E0", PassThruWriteMsgs(ch, &msg, &n, 1000), 0);
        while (GetTickCount() - t0 < 3000) {
            n = 1;
            if (PassThruReadMsgs(ch, rx, &n, 500) != STATUS_NOERROR || !n) continue;
            printf("   rx status=%08X n=%u:", rx[0].RxStatus, rx[0].DataSize);
            for (k = 0; k < rx[0].DataSize; k++) printf(" %02X", rx[0].Data[k]);
            printf("\n");
            if (!(rx[0].RxStatus & (START_OF_MESSAGE | TX_INDICATION | TX_MSG_TYPE)) && rx[0].DataSize > 7 && rx[0].Data[4] == 0x49) {
                printf("   VIN = ");
                for (k = 7; k < rx[0].DataSize; k++) putchar(rx[0].Data[k] >= 32 ? rx[0].Data[k] : '.');
                printf("\n");
                break;
            }
        }
    } else {
        /* periodic tester-present, written but no bus traffic expected to be answered */
        set_can_id(&msg, ISO15765, 0x7DF);
        msg.Data[4] = 0x3E; msg.Data[5] = 0x80; msg.DataSize = 6; msg.TxFlags = ISO15765_FRAME_PAD;
        (void)pid;
    }

    chk("StopMsgFilter", PassThruStopMsgFilter(ch, fid), 0);
    chk("Disconnect", PassThruDisconnect(ch), 0);
    chk("Connect CAN 500k", PassThruConnect(dev, CAN, 0, 500000, &ch), 0);
    set_can_id(&mask, CAN, 0); set_can_id(&patt, CAN, 0);
    chk("PASS_FILTER all", PassThruStartMsgFilter(ch, PASS_FILTER, &mask, &patt, NULL, &fid), 0);
    n = 8;
    {
        long rr = PassThruReadMsgs(ch, rx, &n, 300);
        chk("ReadMsgs CAN 300 ms", rr, n == 0 ? ERR_BUFFER_EMPTY : n < 8 ? ERR_TIMEOUT : 0);
    }
    printf("   %u CAN frames seen in 300 ms\n", n);
    chk("CLEAR_MSG_FILTERS", PassThruIoctl(ch, CLEAR_MSG_FILTERS, NULL, NULL), 0);
    chk("Disconnect CAN", PassThruDisconnect(ch), 0);
    chk("Connect J1850VPW (expect 3)", PassThruConnect(dev, J1850VPW, 0, 10400, &ch), ERR_INVALID_PROTOCOL_ID);
    chk("PassThruClose", PassThruClose(dev), 0);
    chk("re-Open", PassThruOpen(NULL, &dev), 0);
    chk("re-Close", PassThruClose(dev), 0);
    printf(fails ? "%d FAILED\n" : "ALL OK\n", fails);
    return fails != 0;
}
