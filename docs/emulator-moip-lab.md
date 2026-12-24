# MOIP lab: diagnose a virtual ECU through a virtual CAN gateway (MVP)

This is the first working step towards a CIC-side lab where a custom diagnostic request travels
`MOIP client -> fake-moip -> virtual gateway -> virtual CAN -> virtual DDE -> reply -> CIC`.
It is emulator-only and read-only.

## What is already there (branch `moip-emulator`)

- **`emulator/guest/fakes/moip/fake-moip.c`**: guest process, starts before HmiMain, listens on
  **TCP 127.0.0.1:10200** (all interfaces so the QEMU hostfwd can also reach it).  It implements the
  MOIP 1.2 handshake a CFW plugin uses: version 1.2, network status `04`, registry snapshot
  `06/F4, F7, FA`, `REG_MODEL 06/<tester>`, then diagnostic frames `FBlock 06 / FktID 0050`.
  There is **no MOIP handshake/serve code here copied from the third-party plugins**; this is a
  minimal implementation written from their documented wire description.
- **Virtual diagnostic gateway + DDE**: F7 and FA reach `0x12` on `PT-CAN`; F4 only reaches
  K-CAN ECUs (`00`, `40`, `60`) and gets no answer from the DDE (it times out, like the measured car).
  Each request/reply is printed on a synthetic virtual CAN bus: `VCAN TX id=6F1 ...` and
  `VCAN RX id=6F9 ...`.  Short messages are ISO-TP single frames; a reply >7 bytes is shown as
  FF -> FC -> CF frames.  **These IDs are assigned by the lab model, not BMW production IDs.**
- Replies implemented: KWP `1A 80` -> `5A 80 45 4D 55` ("EMU"); UDS `22 F1 50` -> `62 F1 50 45 4D 55`;
  **custom UDS DID `22 F1 99` -> `62 F1 99 4F 4B` (ASCII "OK")**; a 17-char VIN-like reply
  `22 F1 90` -> 20 bytes `62 F1 90 57 42 41 45 4D 55 30...` shown as FF/FC/CF; `3E 00/80/01/02` -> `7E xx`.
  Unknown service -> `7F <sid> 11`; unknown DID -> `7F 22 31`.
- **Unit port `moip`**: every unit now gets a QEMU hostfwd `127.0.0.1:<b+50> -> 169.254.199.99:10200`
  (car65: 52150), shown by `cic unit list`.  The CIC-internal clients still connect to
  `127.0.0.1:10200` unchanged.
- **Virtual CAN bus (text, TCP 10201)**: `fake-moip` also listens on `VCAN` all interfaces.  Any
  connected client receives the same `VCAN ...` lines seen in the log (a monitor).  It may inject a
  11-bit frame with `SEND <idhex> <datahex...>`; the event is logged/broadcast as `VCAN INJECT ...`.
  A valid ISO-TP single frame on **06F1** (`0L` + KWP/UDS, L<=7) is heard by the virtual DDE and gets
  its reply on **06F9**, without a MOIP socket.  The bus is a teaching model: no arbitration/ACK/errors/
  retries/timing and no HMI wiring (the FBlock/FktID translation is a separate missing piece).
- **Host port `vcan`**: QEMU hostfwd `127.0.0.1:<b+51> -> 169.254.199.99:10201` (car65: 52151),
  and **`emulator/aahost/vcan_lab.py`**:
  `... vcan_lab.py --unit car65 send 6F1 0322F199` / `... monitor`.
- **guest-side `/usr/bin/moip-query`**
 (`emulator/guest/fakes/moip/moip-query.c`): the same minimal client compiled
  for SH4 and shipped in the image.  It connects to the guest loopback `127.0.0.1:10200` directly (no
  hostfwd), so the request really originates inside the CIC:
  `cic ctl --unit car65 sh '/usr/bin/moip-query 12 1A80 22F199'`.
- **`emulator/aahost/moip_lab.py`**: host-side MOIP 1.2 client.  It reads the unit port, performs the
  handshake/registration and sends the requests.  It retries up to `--wait` seconds because the guest
  network comes up late (`UNIT-INETD-UP`); run it after HMI-ready or let the default retry wait.

## Try it

```sh
# after the unit is booted with --enable-apps (car65/f13-us65 here)
.venv/bin/python emulator/aahost/moip_lab.py --unit car65 12 1A80 22F150 22F199
# -> 1A80 -> 5A80454D55
# -> 22F150 -> 62F150454D55
# -> 22F199 -> 62F1994F4B        (the custom DID)

.venv/bin/python emulator/aahost/moip_lab.py --unit car65 --tester FA 12 1A80   # works
.venv/bin/python emulator/aahost/moip_lab.py --unit car65 --tester F4 12 1A80   # timeout/no answer

# the virtual CAN monitoring log (in the CIC guest):
.venv/bin/cic ctl --unit car65 sh 'cat /dev/shmem/moip.log'
```

Automated regression: `.venv/bin/cic test moip --jobs 1` (14 checks, fresh f13-us65 image; includes the guest-side query, the 20-byte multi-frame reply and the raw virtual CAN injector).
`vcan_lab.py` is the host face of the same text port: `... --unit car65 monitor` or `... send 6F1 0322F199`.
It shows e.g. `VCAN INJECT id=6F1 dlc=4 03 22 F1 99` followed by `VCAN RX id=6F9 dlc=6 05 62 F1 99 4F 4B`.
The last command shows the full path, for example:

```
MOIP RX tester=F7 source=F7 target=12 request=22 F1 99
GW tester=F7 target=12 bus=PT-CAN req=22 F1 99
VCAN TX id=6F1 dlc=4 03 22 F1 99
VCAN RX id=6F9 dlc=6 05 62 F1 99 4F 4B
MOIP TX tester=F7 reply=62 F1 99 4F 4B
```

## Limits / next steps

- ISO-TP output segmentation is modelled for the diagnostic replies (SF, FF -> FC -> CF), but incoming
  multi-frame requests are not reassembled yet and there is no real timing/BS/STmin state machine.
- `22F190` is the only long (>7 byte) reply currently; a realistic `6C 10 ...` block is still needed.
- The gateway only knows the routes above and the few read-only services.  It is not a CAN controller
  model: no CAN arbitration/errors, no 29-bit IDs, no broadcast signal translation.
- The virtual CAN injector exists now, but it is a text bus, not a CAN controller: 11-bit IDs only, no
  arbitration/ACK/error frames, no bus timing.  An arbitrary frame is only logged; a 06F1 ISO-TP SF
  request reaches the virtual DDE.  Translating a chosen CAN frame into an HMI FBlock (e.g. speed) is
  the next milestone and needs the FBlock/FktID mapping for the target HMI model.
- `mtp03`/GMTP v1 (used by older B0909 plugin paths) is not implemented; only MOIP 1.2.
- MOIP connections are presently served one at a time (a second waits in the listen backlog); the
  vcan port has 16 client slots.  All services are read-only.
