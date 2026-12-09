# op2serial32

**SAE J2534-1 v04.04** DLL (x86, 32-bit) for the **Tactrix OpenPort 2.0** cable. It talks through the
CDC-ACM driver built into Windows (`usbser.sys`, `COMx` port) instead of the Tactrix kernel driver
(`openport.sys`).

It targets machines where the official driver does not load: Windows 11 **ARM64**
(Parallels on Apple Silicon Macs, Surface, Snapdragon). It also works on Windows x86/x64.
Nothing to sign and no driver to install: Windows already enumerates the cable as a "USB Serial Device".

Tested with **FORScan 2.3.72**, which lists and opens it as `OpenPort 2.0 serial (op2serial32)`.

## Hardware

| | |
|---|---|
| Cable | Tactrix OpenPort 2.0 (USB `0403:CC4D`, or `0403:CC4C` with microSD card) |
| Tested firmware | `1.17.4877` |
| Windows | 11 ARM64 (emulated x86). x86/x64: same DLL |
| Protocols | `CAN`, `ISO15765`, `ISO9141`, `ISO14230` (no J1850: not wired on the OP2.0) |

Ford MS-CAN (pins 3/11) is not routed on the OP2.0: you need an adapter that brings it to
pins 6/14, plus the FORScan option "MS-CAN: Shared with HS".

## Installation

1. Plug in the cable. In Device Manager, check *Ports (COM & LPT)* →
   *USB Serial Device (COMx)*. The Tactrix driver is not needed.
2. Unzip `op2serial32-dist.zip`, then run **`install.cmd` as administrator**.
   - Copies files to `C:\Program Files (x86)\op2serial32\`.
   - Registers under `HKLM\SOFTWARE\WOW6432Node\PassThruSupport.04.04\OpenPort 2.0 serial (op2serial32)`.
3. Check: `"C:\Program Files (x86)\op2serial32\j2534test.exe" --registry` must end with `ALL OK`.
   `--stress 200` repeats Open/Connect/Close while a thread reads in a loop (concurrency test;
   it emits a periodic CAN *tester present*, so run it **off-vehicle**).
4. FORScan → *Settings* → *Connection*: type **J2534 Pass-Thru**, adapter
   **OpenPort 2.0 serial (op2serial32)**. Untick **demo mode** in *Settings → General*.

`uninstall.cmd` removes everything. For a manual install, use `op2serial32.reg`.

### COM port

The port is detected through SetupAPI (VID/PID). To force a port: set the environment variable
`OP2_COM=COM5`, or pass the device name `COM5` to `PassThruOpen`.

## Logging

**Disabled by default**: the log contains all traffic in clear text (VIN, SecurityAccess exchanges).
To enable it, set `Logging=1` in the registry key (command printed by `install.cmd`), or set
`OP2_J2534_LOG=<path>`. Every J2534 call and serial exchange is then written to
`%LOCALAPPDATA%\op2serial32\op2serial32.log` (rotated above 32 MB).
Repeated empty ReadMsgs calls are coalesced.

## Architecture

```
FORScan (x86) ──J2534──> op2serial32.dll ──CreateFile(\\.\COMx)──> usbser.sys ──USB CDC──> OpenPort 2.0
                           │
                           ├─ API thread : commands "at… <seq>\r\n", waits for the reply carrying <seq>
                           ├─ reader thread : ReadFile overlapped → op2_stream (tokenizer) → replies / frames
                           ├─ op2proto.c : portable parser (host-tested, ASan/UBSan)
                           └─ ticker thread : periodic messages (scheduled inside the DLL, ~5 ms)
```

- One channel per protocol (`ChannelID == ProtocolID`), 3 simultaneous channels (firmware slots).
- Multi-packet ISO15765 reception: `START_OF_MESSAGE` / segments / end, TX indications, loopback.
- Filters: pass/block/flow-control (mask, pattern, flow), 16 per channel, `atk` on stop.
- Ioctl : `GET/SET_CONFIG`, `READ_VBATT`, `READ_PROG_VOLTAGE`, `CLEAR_TX/RX_BUFFER`,
  `CLEAR_PERIODIC_MSGS`, `CLEAR_MSG_FILTERS`, `FAST_INIT`.
- Rejected: `SetProgrammingVoltage`, `FIVE_BAUD_INIT`, functional message tables.
- Tactrix return conventions for `ReadMsgs`: `ERR_TIMEOUT` if the timeout expires before
  `NumMsgs` messages were read, `ERR_BUFFER_EMPTY` for an empty non-blocking read.

### Cable protocol (summary)

- Command: `at<c>[proto] args… <seq>\r\n` then, for `att`/`atf`/`aty`, the binary body.
  Reply: `ar<c> … <seq>\r\n`. Error: `are <J2534 code> <seq>`.
- Received frame: `ar<proto> <len> <type> <payload>` (CAN: 32-bit µs BE timestamp + 32-bit ID + data).

| Command | Purpose |
|---|---|
| `ati` | firmware version (reply `ari`, no seq) |
| `ata` | closes all channels |
| `ato<p> <flags> <baud> <slot>` | opens a channel |
| `atc<p>` | closes a channel |
| `att<p> <len> <txflags> <timeout µs>` + data | transmit (acknowledged once on the bus) |
| `atf<p> <type> <txflags> <len>` + mask/pattern[/flow] | filter → `arf<p> <id>` |
| `atk<p> <id>` | stop filter |
| `ats<p> <param> <val>` / `atg<p> <param>` | SET/GET_CONFIG |
| `atr 16` / `atr 17` | battery / programming voltage (mV) |
| `aty<p> <len> 0` + data | FAST_INIT K-line |

## Building (macOS/Linux)

```sh
brew install mingw-w64          # i686-w64-mingw32-gcc
make                            # build/op2serial32.dll, build/j2534test.exe, host tests
make dist                       # build/op2serial32-dist.zip + SHA256SUMS.txt
```

`make test` builds the parser for the host with ASan/UBSan, using vectors taken from nc-flash
and real captures from the cable.

## Known limitations

- Periodic messages are emulated inside the DLL (the firmware format is undocumented). Accuracy is about 5 ms,
  enough for a *tester present*.
- `ISO15765` : only standard 11/29-bit IDs have been tested. Extended addresses
  (`ISO15765_ADDR_TYPE`) are passed through to the firmware unchanged.
- Only one application at a time can open the COM port.
- A host that unloads the DLL (`FreeLibrary`) without `PassThruClose` leaks its two threads
  (they hold a reference to the module): no crash, but the port stays open until the process exits.

## Provenance and licenses

Written from two open-source implementations, complemented by measurements on the real cable:

- [`libj2534_openport2`](https://github.com/roffe/libj2534_openport2) (Apache-2.0) :
  command sequencing, `att` with timeout, multi-channel slots, USB protocol reverse engineering.
- [`nc-flash-j2534`](https://github.com/cdufresne81/nc-flash-j2534) (BSD-3-Clause) :
  RX record types, ISO15765 reassembly, `atk`/`aty`, parser test vectors.

See `NOTICE`. Licensed under Apache-2.0. Not affiliated with Tactrix or FORScan.
OpenPort is a trademark of Tactrix Inc.

## Required FORScan setting (validated on a vehicle)

Settings → Connection → *J2534 specific* → **ISO15765 support**: 3rd choice (raw CAN,
`ISO15765_J2534=2` in `%APPDATA%\FORScan\settings.ini`). FORScan then handles
ISO-TP itself on the CAN protocol. In *Auto* (0) or 1 mode, FORScan uses the cable's ISO15765
protocol: the PCM answers (`62 02 00 …` received) but FORScan concludes "Unable to find PCM".

Validated on 2026-12-08 on a 2008 Ford C-MAX 1.6 TDCi (HS-CAN): VIN, PCM/ABS/EPS/IC modules,
DTC reading.
