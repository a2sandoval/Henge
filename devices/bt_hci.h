#ifndef HENGEVM_BT_HCI_H
#define HENGEVM_BT_HCI_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* A virtual USB Bluetooth HCI controller.
 *
 * Identity: a CSR8510 A10 dongle (USB 0x0a12:0x0001, Bluetooth 4.0, HCI 4.0).
 * That chip was chosen on purpose, and the choice matters:
 *
 *  - It needs no firmware download. Broadcom dongles (0x0a5c:*) need a
 *    vendor firmware patch (PatchRAM) before the stack will use them, and
 *    macOS ships no firmware for a dongle it has never seen. CSR chips
 *    come up with the firmware already in ROM, so a virtual one can too.
 *  - macOS 26's bluetoothd adopts a USB Bluetooth controller in user
 *    space by walking IOUSBHostDevice and accepting vendor 0x0a5c (any
 *    product), 0x0a12 (any product) and one Realtek ASUS product, when
 *    the device's class is 0xE0/0xEF/0xFF and its Bluetooth interfaces
 *    open. The kernel no longer matches dongles by ID (that stopped in
 *    macOS 12), so the VID/PID below is for bluetoothd's allowlist and
 *    for the descriptors in devices/xhci.c, not for a kext match.
 *  - Classic Bluetooth features are deliberately advertised as none in
 *    Phase 1 (see bt_hci.c): the transport underneath is the host's
 *    CoreBluetooth, which is BLE-only and never exposes a BD_ADDR, so
 *    claiming classic audio / HID support would be a lie the guest
 *    would then try to use.
 *
 * What this file is: the HCI state machine only. It takes HCI command
 * packets (opcode + params, as they arrive on the USB control endpoint),
 * answers with HCI event packets, and queues them for the xHCI interrupt
 * endpoint. It knows nothing about USB, xHCI, or iOS: the host plugs a
 * transport in with hv_bt_hci_set_transport, and the transport is what
 * talks to the real radio. With no transport, the controller still
 * enumerates and answers bring-up commands, but scanning finds nothing
 * and advertising goes nowhere -- which is exactly the state to test
 * the guest bring-up in, without a phone.
 *
 * AirDrop is NOT in here, and cannot be added at this layer: AirDrop
 * discovery is BLE, but the transfer is AWDL, a proprietary peer-to-peer
 * Wi-Fi mode. iOS exposes neither raw 802.11 frames nor an AWDL
 * interface to an app, and Henge's guest network is virtio Ethernet,
 * not Wi-Fi, so there is no AWDL interface for the guest to bring up.
 * See docs/bluetooth-airdrop.md for the full picture and the fallback
 * that does work today (the Henge shared folder + clipboard).
 */

#define HV_BT_EVENT_MAX 260  /* HCI event: 2-byte header + up to 255 params */
#define HV_BT_ACL_MAX 1024
#define HV_BT_EVENTS 64
#define HV_BT_ACL_QUEUE 16

/* The host radio, behind the virtual controller. Every callback is
   optional; a NULL callback means "that direction is not available",
   and the HCI core answers the guest accordingly instead of hanging. */
typedef struct HvBtTransport {
    void *opaque;
    /* Guest turned LE advertising on: broadcast adv_data (+ scan_rsp
       when the guest is scannable) on the host radio. */
    void (*advertise_start)(void *opaque, const uint8_t *adv, uint8_t adv_len,
                            const uint8_t *scan_rsp, uint8_t scan_rsp_len);
    void (*advertise_stop)(void *opaque);
    /* Guest turned LE scanning on/off: report what the host hears with
       hv_bt_hci_le_report(). filter_duplicates is the guest's Filter
       Duplicates byte from LE Set Scan Enable: when it is set, the
       host must report each peer once per scan instead of on every
       advertisement it hears. */
    void (*scan_start)(void *opaque, int filter_duplicates);
    void (*scan_stop)(void *opaque);
    /* Guest asked to connect to peer_addr (LE Create Connection). The
       mapping itself is possible -- discovery hands the bridge a real
       CBPeripheral, so a synthetic-address-to-peripheral table can
       resolve it -- but Phase 1 leaves this NULL anyway: the guest
       talks ATT over L2CAP fixed channel 4 after connecting, and
       there is no ATT layer yet. Connecting without it would hand the
       guest an ACL handle with no peer, which is worse than failing.
       So the core answers the guest with a failed Connection Complete
       instead of pretending. See docs/bluetooth-airdrop.md. */
    void (*connect)(void *opaque, const uint8_t peer_addr[6], uint8_t peer_addr_type);
} HvBtTransport;

typedef struct HvBtHci {
    pthread_mutex_t mu;
    uint8_t bd_addr[6];
    uint8_t local_name[248];
    uint8_t adv_data[31];
    uint8_t adv_len;
    uint8_t scan_rsp[31];
    uint8_t scan_rsp_len;
    int adv_enabled;
    int scan_enabled;
    int le_event_mask[8];
    uint8_t event_mask[8];
    uint8_t event_mask_page2[8];
    uint8_t le_host_supported; /* Write LE Host Supported (0x0C6D) */
    uint8_t le_simul_host;    /* ...and whether LE + BR/EDR run together */
    uint16_t pending_create_handle; /* 0: no LE Create Connection outstanding */
    uint8_t pending_create_addr[6];
    uint8_t pending_create_addr_type;
    HvBtTransport transport;
    /* Queued HCI events (interrupt endpoint) and ACL packets (bulk IN). */
    uint8_t events[HV_BT_EVENTS][HV_BT_EVENT_MAX];
    uint16_t event_len[HV_BT_EVENTS];
    uint32_t event_head, event_tail;
    uint8_t acl[HV_BT_ACL_QUEUE][HV_BT_ACL_MAX];
    uint16_t acl_len[HV_BT_ACL_QUEUE];
    uint32_t acl_head, acl_tail;
    uint64_t commands, events_sent, events_dropped, acl_out, acl_dropped;
} HvBtHci;

/* The counters, for a future debug screen. events_dropped counts
   events the 64-slot queue could not take (see bt_hci.c); it is
   reset only by hv_bt_hci_reset. */
typedef struct {
    uint64_t commands, events_sent, events_dropped, acl_out, acl_dropped;
} HvBtHciStats;
HvBtHciStats hv_bt_hci_stats(HvBtHci *b);

/* bd_addr: the controller's address, from cfg mac_bt0. NULL or all-zero
   falls back to the locally-administered 02:48:56:4d:00:02. */
HvBtHci *hv_bt_hci_create(const uint8_t bd_addr[6]);
void hv_bt_hci_destroy(HvBtHci *b);
/* Back to power-on state (HCI Reset, plus clearing the queues). The
   transport is kept: a snapshot restore resets the controller, it does
   not unplug the radio. */
void hv_bt_hci_reset(HvBtHci *b);
void hv_bt_hci_set_transport(HvBtHci *b, const HvBtTransport *t);

/* One HCI command packet: opcode (little-endian), param length, params.
   Returns 0, and queues the Command Complete / Command Status (and any
   follow-up) event for hv_bt_hci_poll_event(). */
int hv_bt_hci_command(HvBtHci *b, const uint8_t *pkt, size_t len);
/* One ACL data packet from the guest (bulk OUT). Phase 1 has no L2CAP
   endpoint, so the payload is dropped -- but a Number of Completed
   Packets event is still queued, or the guest's ACL queue would stall. */
int hv_bt_hci_acl_out(HvBtHci *b, const uint8_t *pkt, size_t len);
/* Host -> guest: one LE advertising report, as if the controller had
   heard it while scanning. Ignored unless scanning is enabled. */
void hv_bt_hci_le_report(HvBtHci *b, const uint8_t addr[6], uint8_t addr_type,
                         int8_t rssi, const uint8_t *adv, uint8_t adv_len);
/* Host -> guest: the LE Create Connection the transport accepted has
   finished, successfully or not. Only a transport with a connect
   callback ever needs this; without one the core answers at once. */
void hv_bt_hci_le_connection_complete(HvBtHci *b, uint8_t status, uint16_t handle,
                                      uint8_t addr_type, const uint8_t addr[6]);
/* Host -> guest: an ACL packet for a connection the host established.
   Returns 0 if queued. */
int hv_bt_hci_acl_inject(HvBtHci *b, const uint8_t *pkt, size_t len);
/* Drain one queued HCI event into buf (at most max_len). Returns the
   length, or 0 when the queue is empty. */
int hv_bt_hci_poll_event(HvBtHci *b, uint8_t *buf, size_t max_len);
/* Drain one queued ACL packet into buf. Returns the length, or 0. */
int hv_bt_hci_poll_acl(HvBtHci *b, uint8_t *buf, size_t max_len);

#endif
