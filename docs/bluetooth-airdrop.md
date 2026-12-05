# Bluetooth and AirDrop

The guest Mac had no Bluetooth at all: Henge's xHCI controller only had
two devices (keyboard, trackpad), and its network was virtio Ethernet,
not Wi-Fi. This branch adds the first half -- a real Bluetooth
controller the guest can see -- and documents, honestly, why the second
half (native AirDrop) is not a matter of adding one more device.

## What works now (Phase 1)

- The guest sees a USB Bluetooth controller on xHCI port 3: a CSR8510
  A10 dongle (USB `0x0a12:0x0001`, Bluetooth 4.0). Bluetooth appears in
  the guest's Settings, with the address from the config region
  (`mac_bt0`, `02:48:56:4d:00:02` by default).
- BLE discovery works both ways, through the host iPhone/iPad's
  CoreBluetooth:
  - Guest scanning finds nearby BLE devices (they show up in the
    guest's Bluetooth settings / AirDrop discovery list as nearby
    devices -- see the caveat on addresses below). Reports are rate
    limited to one per device per second, and the guest's Filter
    Duplicates setting is honoured (LE Set Scan Enable's second
    byte reaches the bridge, which asks iOS for duplicates only
    when the guest allows them). The event queue also reserves
    headroom: once it holds 56 of its 64 events, only non-advertising
    events get in, so a burst of scan reports cannot swallow a
    Command Complete and stall the guest's HCI command. Dropped
    events are counted (`hv_bt_hci_stats()`), reset only by HCI Reset.
  - Guest advertising makes the guest discoverable to nearby Apple
    devices -- as its name and service UUIDs, which is all iOS lets
    an app advertise. The guest's manufacturer data does not go out
    (`CBPeripheralManager` drops that key silently), so the bridge
    does not send it. Long names are shortened to fit the 31-byte
    packet instead of being dropped, and 128-bit service UUIDs are
    carried (AD `0x07`, or `0x06` when only a prefix fits). Service
    UUIDs are stored little-endian on the air; the 16-bit UUIDs used
    to go out byte-reversed (`CBUUID.data` is big-endian).
  - Discovery reports carry service data (AD `0x16` for a 16-bit
    service UUID, `0x21` for 128-bit), UUID little-endian with the
    payload after it. This is the field the passkey hybrid flow
    needs (see below): the phone's `0xFFF9` advertisement carries
    its 20-byte encrypted payload as service data, and without it
    the guest sees the UUID but cannot decrypt the advertisement.
    The builder gives service data priority over manufacturer data
    and TX power (a TX power field that would push the packet over
    31 bytes is skipped instead); a long name can still crowd it
    out, since the name shortens to fill the space left.
- The controller answers the guest's full init sequence: Set Event
  Mask, Host Buffer Size, Set Event Filter, Read Local Extended
  Features, Read/Write LE Host Supported, Set Event Mask Page 2, and
  the rest of the bring-up set. Read Local Supported Commands returns
  a bitmap of exactly the commands the core implements -- positions
  from the spec's table, cross-checked against a btmon dump of a real
  CSR8510. (The earlier all-ones bitmap claimed commands the core
  then answered with Unknown HCI Command, which can read as the
  controller being rejected.)
- The bridge detaches before the VM is freed, on every shutdown path
  (a weak reference from `henge-vm.c`, so the Mac test tool, which
  has no bridge, is unaffected). Attaching always (re)sets the
  transport, so a second session cannot inherit a stale one.
- A snapshot restore replugs the dongle: the port drops, the guest
  acknowledges the disconnect, and the dongle comes back and is
  re-enumerated from scratch, re-syncing the guest's bluetoothd with
  the reset controller and the host radio. A snapshot taken with the
  dongle present cannot be restored with `HV_NO_BT=1` (and vice
  versa) -- the flag is mixed into the snapshot fingerprint.
- Settings shows a one-line Bluetooth status (off / permission
  denied / on), so a silent failure is visible instead of a toggle
  that does nothing.
- `HV_NO_BT=1` (in `henge-env.txt`) removes the controller entirely,
  as if it were unplugged, for debugging.
- The HCI core is tested without a Mac: `make test-bt-hci`.
- Bring-up diagnostics: with `HV_XHCI_LOG=1`, each unhandled HCI
  opcode is logged once to stderr, and dropped events are logged
  (at most once a second) with the running total. `hv_bt_hci_stats()`
  returns the counters (commands, events sent/dropped, ACL out/dropped)
  for a future debug screen; there is no UI for them yet.

## Passkeys: the hybrid (caBLE) transport

This is the flow that was stuck, and the correction to an earlier
assumption in this document. The guest Mac shows a passkey QR code,
the phone scans it, and the phone then stays on "scanning" until
something on the Mac side answers. The earlier working assumption
was that the phone connects to the Mac over BLE and the two exchange
a GATT handshake -- the original Google caBLE v1 flow (2017-2019),
which does need a GATT connection and an ATT layer. That is not what
a 2026 macOS (26.6.2) Safari/Chrome QR flow does. The modern hybrid
transport (CTAP 2.2 §11.5, Proposed Standard July 2025) uses BLE
only as a proximity oracle, and no GATT connection or ATT at all:

1. The Mac shows a `FIDO:/` QR: a CBOR map with a compressed P-256
   public key, a 16-byte QR secret, and the tunnel-server domains.
2. The phone scans the QR, derives keys from the QR secret, and
   broadcasts an encrypted 20-byte advertisement under service UUID
   `0xFFF9` -- flags, the UUID in an AD `0x03` field, and the 20
   encrypted bytes as service data in an AD `0x16` field (31 bytes
   total, exactly a legacy packet).
3. The Mac, scanning for `0xFFF9`, decrypts the advertisement to get
   a connection nonce, a routing ID, and a tunnel server ID.
4. Both devices join a WebSocket tunnel (`wss://cable.ua5v.com` or
   `wss://cable.auth.com`); a Noise handshake secures it and CTAP
   runs inside it. No authentication data flows over BLE.

So the guest Mac is the BLE *central* (scanner) here and the phone
is the BLE *peripheral* (advertiser) -- the reverse of the v1
framing. The bridge already delivered the `0xFFF9` service UUID to
the guest, but it dropped the service data: `bt_adv_data_from_
dictionary` never read `CBAdvertisementDataServiceDataKey`, and
`hv_bt_adv_build` had no service-data parameter. The guest's
bluetoothd therefore saw the advertisement but could not decrypt
it, could not get the nonce/routing ID/tunnel ID, and could not
join the tunnel -- which is exactly the observed symptom (the phone
stays on "scanning", waiting for the Mac to connect to the tunnel).
The fix carries service data through the discovery direction
(`devices/bt_adv.{c,h}`, `ios/Henge/Native/henge-bt.m`); the
caBLE-shaped advertisement (flags + `0xFFF9` + 20-byte service data)
is covered by a test in `tests/test_bt_hci.c` and fits in 31 bytes.

What this does *not* need, and therefore was *not* built: an
incoming LE connection, a GATT server, or an ATT proxy. Those belong
to the obsolete v1 flow. The guest's advertising direction does not
carry service data either (CoreBluetooth's `startAdvertising`
honours only the local name and service UUIDs, so the bridge would
have nowhere to put it) -- but the guest is the scanner in this
flow, so that does not matter. CTAP 2.3 (February 2026) adds BLE as
an *optional* data channel beside WebSockets; the QR data-channels
key is absent in the usual flow, so WebSockets is the channel, and
even the BLE data channel is an L2CAP channel, not ATT on fixed
channel 4. The FIDO BLE service (`0xFFFD`, characteristics
`F1D0FFF1`/`F1D0FFF2`/`F1D0FFF3`/`00002A28`) is a different thing
again -- the CTAP-over-BLE transport for roaming authenticators
(BLE security keys), not the hybrid QR flow.

On-device check (not yet done): install a build with the fix on
the iPad, start the guest Mac, open a passkey sign-in that shows
the QR code, scan it with the phone, and confirm the phone leaves
the "scanning" state and the sign-in completes. Confirm the guest
sees the `0xFFF9` advertisement with its service data
(`HV_XHCI_LOG=1` plus the guest's
`log show --predicate 'process == "bluetoothd"'`), and that
existing Bluetooth (discovery both ways, snapshot replug) still
works. Two open questions ride on that test: whether the guest's
bluetoothd, once it has the service data, completes the tunnel join
through the guest's virtio Ethernet network (it should -- the
tunnel is over the internet -- but it is unverified), and whether
the 1-second per-peripheral rate limit in `didDiscoverPeripheral`
delays the first `0xFFF9` report enough to matter (it should not:
the limit is per-peripheral and the first report passes at once).

## Why a CSR8510, not a Broadcom

Three reasons, all about what macOS actually does on Apple Silicon:

1. **No firmware download.** Broadcom dongles (`0x0a5c:*`) need a vendor
   firmware patch (PatchRAM) before the stack will use them, and macOS
   ships no firmware for a dongle it has never seen. CSR chips come up
   with firmware in ROM, so a virtual one can too.
2. **bluetoothd adopts it.** Since macOS 12 the kernel no longer matches
   USB Bluetooth dongles by ID. On macOS 26, `bluetoothd` walks
   `IOUSBHostDevice` in user space and accepts vendor `0x0a5c` (any
   product), `0x0a12` (any product) and one Realtek ASUS product, when
   the device class is `0xE0`/`0xEF`/`0xFF` and its Bluetooth interfaces
   open. The CSR8510's descriptors are written to pass exactly that
   check.
3. **Classic features are not claimed.** The radio underneath is
   CoreBluetooth, which is BLE-only, so the controller advertises no
   classic optional features. Claiming SCO audio or classic HID would
   be a promise the transport cannot keep.

## What does not work yet, and why

### BLE connections

iOS never exposes a BLE peripheral's real BD_ADDR to an app. The
addresses the guest sees for discovered devices are therefore
synthetic -- `0x02` plus five bytes hashed from the peripheral's
CoreBluetooth identifier, stable for the session. The mapping back
is *not* the blocker it was first thought to be: discovery hands the
bridge a real `CBPeripheral`, so a synthetic-address-to-peripheral
table can resolve a guest LE Create Connection to a host peripheral.
The blocker is what comes after connecting: the guest talks ATT over
L2CAP (fixed channel, CID 4), and there is no L2CAP/ATT layer in the
HCI core and no fixed-channel API on iOS (`openL2CAPChannel:` is for
PSM credit-based channels, not ATT). So the HCI core still answers
a Create Connection with a failed Connection Complete (Page Timeout)
instead of pretending to connect -- connecting without ATT would be
worse than failing, because the guest would then try to use an ACL
handle that has no peer. Building that ATT proxy (peripheral table
with a ~30 s TTL, strong `CBPeripheral` references, a
synthetic-handle ATT translator) is still the remaining work for
BLE connections, and it is probably only worth it for sensors
(battery, heart rate); BLE HID is a dead end, since iOS owns
HID-over-GATT itself. It is *not* needed for passkeys: the modern
hybrid (caBLE) flow makes no BLE connection at all (see the
Passkeys section above), so the Page Timeout on LE Create
Connection is no longer the passkey blocker -- the dropped service
data was.

### Classic Bluetooth

Audio (A2DP/HFP), classic HID, and classic file transfer need a
classic transport. CoreBluetooth has none. There is no supported iOS
API that gives an app raw Bluetooth HCI or L2CAP to the host radio.

### Native AirDrop -- the hard limit

AirDrop is two radios, not one:

1. **Discovery over Bluetooth LE** -- this branch provides it.
2. **Transfer over AWDL** (Apple Wireless Direct Link), a proprietary
   peer-to-peer Wi-Fi mode. The two devices build their own Wi-Fi
   bridge for the transfer and tear it down afterwards. AirDrop needs
   Wi-Fi switched on even though it never touches a router.

The guest has no Wi-Fi interface at all -- its network is a virtio
Ethernet device -- and even a virtual Wi-Fi device would not help:
AWDL needs raw 802.11 frames and channel control, which iOS does not
expose to apps, and Henge cannot present an AWDL interface to the
guest without it. The same wall stops every other macOS VM on iOS:
Virtualization.framework guests and UTM/QEMU macOS guests have no
Bluetooth or AirDrop either, for the same reason.

Third-party Bluetooth dongles do not fix this on real Macs either:
Continuity features (Handoff, AirDrop, Universal Clipboard) require
genuine Apple Bluetooth/Wi-Fi hardware, even when a dongle gives a Mac
working Bluetooth pairing and audio.

So: **native AirDrop to/from the guest Mac is not achievable on stock
iOS in this architecture.** Anyone claiming otherwise is selling a
different feature under AirDrop's name. What *is* achievable, and what
this branch keeps as the working path, is in the next section.

## The fallback that works today: Henge Share

Henge already moves files between the guest and the host without
AirDrop: the shared folder (`~/Henge` on the Mac, Files > Henge >
Shared on the device) and the clipboard, served over the guest's
network by `host/share.c` and installed by `tools/henge-agent.m`.
To send a file to the guest Mac, put it in the shared folder on the
device (or share it to Henge from another app); to send one back, put
it in `~/Henge` on the Mac. That covers the actual job -- "get this
file onto / off the Mac" -- without pretending the AirDrop sheet is
involved.

A future Phase 2 could add an AirDrop-*compatible* transfer (the
open-source AirDrop protocol over the local network, mDNS + TLS)
as a guest LaunchAgent paired with a Henge share extension -- files
would move phone-to-Mac over the local network, but the macOS
AirDrop UI itself would still not be the transport. That is a
separate project, not a device fix. Note: OpenDrop, the usual
reference implementation, is GPL-3.0, so nothing can be borrowed
from it -- a compatible transfer would have to be written from the
protocol, not from its code. The share extension is the better first
step anyway: the guest agent already polls the shared folder every
5 seconds, so a share extension writing into it plus an arrival
push from `host/share.c` is a small, honest feature on its own.

## How it is built

```
guest bluetoothd / IOBluetooth
  |  USB: HCI commands (control EP), events (interrupt IN), ACL (bulk)
  v
devices/xhci.c          port 3, CSR8510 descriptors (0x0a12:0x0001)
  |
  v
devices/bt_hci.c        HCI state machine, event/ACL queues
  |  HvBtTransport (advertise/scan callbacks; connect is NULL in Phase 1)
  v
ios/Henge/Native/henge-bt.m   CoreBluetooth bridge (app target only)
  |  CBCentralManager scan -> LE Advertising Reports
  |  CBPeripheralManager advertise <- guest LE advertising data
  v
this iPhone/iPad's Bluetooth radio
```

- `devices/bt_hci.h` / `bt_hci.c`: the HCI core. Pure C11, no machine
  or iOS dependency. Handles Reset, Read Local Version / BD_ADDR /
  Buffer Size / Supported Commands / Features / Extended Features,
  Set Event Mask (and Page 2), Set Event Filter, Host Buffer Size,
  Host Number of Completed Packets, Set Controller To Host Flow
  Control, Read/Write LE Host Supported, the LE command set (event
  mask, buffer size, features, advertising data/scan response,
  advertise/scan enable, create connection, white list, supported
  states), and ACL out (payload dropped in Phase 1, but Number of
  Completed Packets is still queued so the guest's ACL queue cannot
  stall). Unknown commands answer Unknown HCI Command, the correct
  HCI reply, and are logged once each under `HV_XHCI_LOG`. Event
  masks reset to their spec defaults (classic all-on, LE `0x1f`).
  A Create Connection shorter than 14 bytes is rejected with
  Invalid HCI Command Parameters instead of being read as address
  zero. The event queue reserves headroom for command replies (see
  above) and counts drops; `hv_bt_hci_stats()` exposes the counters.
- `devices/bt_adv.{c,h}`: the byte-level advertising packet builder
  (flags, name fitting, UUID byte order), in plain C so the unit
  tests cover it. The bridge only converts CoreBluetooth objects
  into its inputs. Picked up by the iOS build through the
  `devices/*.c` glob; the test target lists it explicitly.
- `devices/xhci.{c,h}`: port 3 and the third device. HCI commands
  arrive as class requests on the control endpoint and are picked up
  in the DATA stage; HCI events go out on the interrupt endpoint
  (DCI 3), ACL in/out on the bulk endpoints (DCI 5 in, DCI 4 out).
  The `HvBtHci *bt` pointer sits before `usbcmd` in the struct, so
  the snapshot ranges never save it; a snapshot restore resets the
  controller and replugs the dongle (`hv_xhci_bt_replug`), and the
  guest's bluetoothd re-initialises it on re-enumeration.
- `host/snapshot.c`: the restore path resets the controller, replugs
  port 3, and refuses a restore when `HV_NO_BT` differs from the
  snapshot's (the flag is mixed into the fingerprint).
- `host/vm.c`: `mac_bt0` (`02:48:56:4d:00:02`) and `mac_wifi0`
  (`...:03`) join `mac_en0` (`...:01`) under one
  locally-administered prefix.
- `ios/Henge/Native/henge-bt.{h,m}`: the bridge. Created on first
  attach (after a successful boot/resume, from
  `HengeBluetoothBridge.attachIfEnabled()` in SessionView); the
  managers are created on the main queue, and transport callbacks hop
  there from the guest CPU thread. Discovery reports are rate limited
  to one per peripheral per second, and the guest's Filter Duplicates
  setting is passed through to the scan options (and remembered, so
  a scan restarted when Bluetooth powers on late keeps it). Detach
  (called through a weak reference from `henge-vm.c` before the board
  is freed) clears the transport synchronously and stops the managers
  on the main queue.
- `ios/Henge/Bluetooth/HengeBluetoothBridge.swift`: the Settings
  toggle (`henge.bluetooth.enabled`, on by default), the attach
  call, and the one-line status shown under the toggle.
- `ios/Henge/Info.plist`: `NSBluetoothAlwaysUsageDescription` /
  `NSBluetoothPeripheralUsageDescription` -- without these, iOS
  refuses to create the managers at all. The first attach is when
  the permission prompt appears.
- `ios/project.yml`: links CoreBluetooth.

## Verifying it

On a Mac (this repo's normal build):

```
make test-bt-hci        # HCI core: bring-up, LE advertise/scan, ACL
make test               # full suite, now including test_bt_hci
```

On a phone, after sideloading a build from this branch:

1. Start a Mac (Golden Gate / macOS 27 works; the controller is
   version-independent). Bluetooth should appear in System Settings,
   on, with no "No Bluetooth hardware" error.
2. Open Bluetooth settings on the guest and on a nearby iPhone: the
   guest should list nearby BLE devices, and the nearby iPhone's
   Bluetooth screen should see the guest advertising under the name
   the guest set (the local-name field of the advertising packet the
   guest builds; service UUIDs go out with it, manufacturer data
   does not).
3. `HV_XHCI_LOG=1` in `henge-env.txt` logs the guest's USB control
   requests, including the Bluetooth ones, to `henge.log`. It also
   logs each unhandled HCI opcode once and any dropped HCI events,
   which is the first thing to check if the guest's Bluetooth stack
   stalls or the controller seems to ignore a command.
4. AirDrop: open Finder > AirDrop on the guest. It will show the
   AirDrop window, but the guest will not appear as an AirDrop target
   on other devices, and no other device will appear as a target in
   it -- that is the AWDL limit above, not a bug in this branch.
   Use the shared Henge folder for the file itself.

## Open questions (for the next person)

- Is the 16-bit UUID reversal right on a real device? The fix rests
  on documentation, not a measurement: `CBUUID.data` is big-endian
  and the air format is little-endian (Plugin.BLE's iOS code reverses
  `CBUUID.data` for the same reason). The definitive check is still
  to print `[CBUUID UUIDWithString:@"180D"].data` on a Mac or device
  and confirm it is `<18 0d>`, then watch a scan result advertising
  0x180D reach the guest as bytes `0d 18` in an AD `0x03` field.
- The reverse direction may have the same byte-order bug: when the
  guest advertises a 128-bit service UUID, the bridge passes the
  little-endian air bytes straight to `[CBUUID UUIDWithData:]`,
  which expects big-endian order, so the UUID nearby devices see
  may be byte-reversed. Suspected, not verified, and deliberately
  left out of the follow-up fixes -- check it the same way as above.
- BLE connections: the address-to-peripheral mapping is solved in
  principle (a synthetic-address-to-`CBPeripheral` table, since
  discovery hands the bridge real `CBPeripheral` objects). The
  remaining work is the ATT proxy on L2CAP fixed channel 4, which
  needs a new layer in the HCI core. Worth it only for sensors --
  not for passkeys, which need no BLE connection (see the Passkeys
  section).
- Does the snapshot replug actually re-sync the guest? It is staged
  on the guest acknowledging the disconnect by clearing the
  connect-change bit; if macOS's driver handles that differently,
  the dongle stays unplugged after a restore until the next
  controller reset. Test: snapshot with Bluetooth advertising on,
  restore, and watch whether the guest re-enumerates port 3.
- Does macOS 27's bluetoothd accept the CSR8510 on a VirtualMac2,1
  guest exactly as macOS 26.4.1's did, or does Golden Gate add a
  model/identity check (the guest reports as a virtual Mac)? The
  bring-up path is testable on a phone with `HV_XHCI_LOG=1`; if
  bluetoothd ignores the dongle, its log (`log show --predicate
  'process == "bluetoothd"'`) will say why, and the VID/PID or
  class in `devices/xhci.c` is the place to adjust -- not the HCI
  core.
- Is there a supported iOS API, in any entitlement, that exposes
  AWDL or raw 802.11 to an app? As of iOS 27 there is none public;
  if one appears (e.g. for a specific entitlement), the AirDrop
  half becomes a virtual Wi-Fi + AWDL device, a project on the
  scale of this whole branch again.
