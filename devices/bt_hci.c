#include "bt_hci.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Bring-up diagnostics, behind the same flag the xHCI code logs
   under (HV_XHCI_LOG). getenv is called on every check, not cached:
   the log sites are rare (an unhandled opcode, a drop), and a cached
   value would ignore a flag set after the first call. */
static int bt_log_enabled(void) { return getenv("HV_XHCI_LOG") != NULL; }

/* Each unhandled opcode is logged once, so a guest that keeps sending
   one does not flood stderr. The seen-set is process-lifetime on
   purpose: it is a diagnostic, and a second session sending the same
   opcode has nothing new to say. Recorded only when actually logging,
   so an opcode first seen with the flag off still logs once the flag
   is on. */
static void bt_log_unhandled(uint16_t opcode) {
    if (!bt_log_enabled()) return;
    static uint16_t seen[16];
    static size_t nseen;
    for (size_t i = 0; i < nseen; i++) if (seen[i] == opcode) return;
    if (nseen < sizeof seen / sizeof seen[0]) seen[nseen++] = opcode;
    fprintf(stderr, "henge: bluetooth: unhandled HCI opcode 0x%04x\n", opcode);
}

/* The drop counter, logged when it changes and at most once a second:
   a burst of scan reports could otherwise write a line per drop. */
static void bt_dropped_log_locked(HvBtHci *b) {
    if (!bt_log_enabled()) return;
    static time_t last;
    time_t now = time(NULL);
    if (now == last) return;
    last = now;
    fprintf(stderr, "henge: bluetooth: %llu HCI events dropped (queue full)\n",
            (unsigned long long)b->events_dropped);
}

/* HCI opcodes (OGF << 10 | OCF). Only the ones the guest asks about at
   bring-up, plus the LE set AirDrop discovery needs, are listed. */
enum {
    OP_RESET = 0x0c03,
    OP_SET_EVENT_MASK = 0x0c01,
    OP_SET_EVENT_FILTER = 0x0c05,
    OP_SET_EVENT_MASK_PAGE2 = 0x0c63,
    OP_HOST_BUFFER_SIZE = 0x0c33,
    OP_HOST_NUM_COMPLETED_PACKETS = 0x0c35,
    OP_SET_CONTROLLER_TO_HOST_FLOW = 0x0c31,
    OP_READ_LE_HOST_SUPPORTED = 0x0c6c,
    OP_WRITE_LE_HOST_SUPPORTED = 0x0c6d,
    OP_READ_LOCAL_VERSION = 0x1001,
    OP_READ_LOCAL_COMMANDS = 0x1002,
    OP_READ_LOCAL_FEATURES = 0x1003,
    OP_READ_LOCAL_EXTENDED_FEATURES = 0x1004,
    OP_READ_BUFFER_SIZE = 0x1005,
    OP_READ_BD_ADDR = 0x1009,
    OP_READ_LOCAL_NAME = 0x0c14,
    OP_WRITE_LOCAL_NAME = 0x0c52,
    OP_WRITE_SCAN_ENABLE = 0x0c1a,
    OP_WRITE_CLASS_OF_DEVICE = 0x0c24,
    OP_READ_CLASS_OF_DEVICE = 0x0c23,
    OP_WRITE_PAGE_TIMEOUT = 0x0c18,
    OP_WRITE_INQUIRY_MODE = 0x0c45,
    OP_LE_SET_EVENT_MASK = 0x2001,
    OP_LE_READ_BUFFER_SIZE = 0x2002,
    OP_LE_READ_LOCAL_FEATURES = 0x2003,
    OP_LE_SET_RANDOM_ADDRESS = 0x2005,
    OP_LE_SET_ADV_PARAMS = 0x2006,
    OP_LE_SET_ADV_DATA = 0x2008,
    OP_LE_SET_SCAN_RSP_DATA = 0x2009,
    OP_LE_SET_ADVERTISE_ENABLE = 0x200a,
    OP_LE_SET_SCAN_PARAMS = 0x200b,
    OP_LE_SET_SCAN_ENABLE = 0x200c,
    OP_LE_CREATE_CONNECTION = 0x200d,
    OP_LE_CREATE_CONNECTION_CANCEL = 0x200e,
    OP_LE_READ_WHITE_LIST_SIZE = 0x200f,
    OP_LE_CLEAR_WHITE_LIST = 0x2010,
    OP_LE_ADD_WHITE_LIST = 0x2011,
    OP_LE_REMOVE_WHITE_LIST = 0x2012,
    OP_LE_SET_HOST_CHANNEL_CLASS = 0x2014,
    OP_LE_READ_SUPPORTED_STATES = 0x201c,
};

/* HCI error codes. */
enum { HCI_SUCCESS = 0x00, HCI_UNKNOWN_COMMAND = 0x01, HCI_UNKNOWN_CONN_ID = 0x02,
       HCI_PAGE_TIMEOUT = 0x04, HCI_COMMAND_DISALLOWED = 0x0c, HCI_INVALID_PARAMS = 0x12 };

/* Spec defaults for the event masks, restored on every reset. Classic:
   every event enabled. LE: 0x1f, the five original LE meta events
   (Connection Complete, Advertising Report, Connection Update Complete,
   Read Remote Used Features Complete, Long Term Key Request). The guest
   sets its own masks during init; nothing in this file filters on them
   yet, but a zeroed mask after a reset is a trap for the day it does. */
static void bt_default_masks_locked(HvBtHci *b) {
    memset(b->event_mask, 0xff, sizeof b->event_mask);
    memset(b->event_mask_page2, 0, sizeof b->event_mask_page2);
    memset(b->le_event_mask, 0, sizeof b->le_event_mask);
    b->le_event_mask[0] = 0x1f;
}

static void queue_event_locked(HvBtHci *b, const uint8_t *pkt, size_t len) {
    if (len > HV_BT_EVENT_MAX) len = HV_BT_EVENT_MAX;
    uint32_t queued = b->event_tail - b->event_head;
    if (queued >= HV_BT_EVENTS) { /* full: drop, don't block the guest */
        b->events_dropped++;
        bt_dropped_log_locked(b);
        return;
    }
    /* Headroom: once the queue holds HV_BT_EVENTS - 8 events, only
       events that are not LE advertising reports get in. A burst of
       scan reports used to swallow Command Complete / Command Status
       replies, stalling the guest's HCI command until it timed out. */
    if (queued >= HV_BT_EVENTS - 8 && len >= 3 && pkt[0] == 0x3e && pkt[2] == 0x02) {
        b->events_dropped++;
        bt_dropped_log_locked(b);
        return;
    }
    unsigned at = b->event_tail % HV_BT_EVENTS;
    memcpy(b->events[at], pkt, len);
    b->event_len[at] = (uint16_t)len;
    b->event_tail++;
    b->events_sent++;
}

/* Command Complete: event 0x0E, [num_packets=1, opcode, status, return params...]. */
static void cmd_complete_locked(HvBtHci *b, uint16_t opcode, uint8_t status,
                                const uint8_t *params, size_t params_len) {
    uint8_t pkt[HV_BT_EVENT_MAX];
    pkt[0] = 0x0e;
    pkt[1] = (uint8_t)(4 + params_len);
    pkt[2] = 1;
    pkt[3] = (uint8_t)(opcode & 0xff);
    pkt[4] = (uint8_t)(opcode >> 8);
    pkt[5] = status;
    if (params_len) memcpy(pkt + 6, params, params_len);
    queue_event_locked(b, pkt, 6 + params_len);
}

/* Command Status: event 0x0F, [status, num_packets=1, opcode]. */
static void cmd_status_locked(HvBtHci *b, uint16_t opcode, uint8_t status) {
    uint8_t pkt[6] = {0x0f, 4, status, 1, (uint8_t)(opcode & 0xff), (uint8_t)(opcode >> 8)};
    queue_event_locked(b, pkt, sizeof pkt);
}

/* LE Meta event, subevent + params. */
static void le_meta_locked(HvBtHci *b, uint8_t subevent, const uint8_t *params, size_t params_len) {
    uint8_t pkt[HV_BT_EVENT_MAX];
    pkt[0] = 0x3e;
    pkt[1] = (uint8_t)(1 + params_len);
    pkt[2] = subevent;
    if (params_len) memcpy(pkt + 3, params, params_len);
    queue_event_locked(b, pkt, 3 + params_len);
}

static void le_connection_complete_locked(HvBtHci *b, uint8_t status, uint16_t handle,
                                          uint8_t addr_type, const uint8_t addr[6]) {
    uint8_t p[18];
    p[0] = status;
    p[1] = (uint8_t)(handle & 0xff);
    p[2] = (uint8_t)(handle >> 8);
    p[3] = 0; /* role: master (central) */
    p[4] = addr_type;
    memcpy(p + 5, addr, 6);
    p[11] = 0x18; p[12] = 0x00; /* connection interval 30 ms */
    p[13] = 0x00; p[14] = 0x00; /* latency */
    p[15] = 0xc8; p[16] = 0x00; /* supervision timeout 2 s */
    p[17] = 0x00; /* master clock accuracy */
    le_meta_locked(b, 0x01, p, sizeof p);
}

HvBtHci *hv_bt_hci_create(const uint8_t bd_addr[6]) {
    HvBtHci *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    pthread_mutex_init(&b->mu, NULL);
    static const uint8_t fallback[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x02};
    const uint8_t *a = bd_addr;
    int all_zero = 1;
    if (a) for (int i = 0; i < 6; i++) if (a[i]) all_zero = 0;
    if (!a || all_zero) a = fallback;
    memcpy(b->bd_addr, a, 6);
    memcpy(b->local_name, "Henge BT", 9);
    bt_default_masks_locked(b);
    return b;
}

void hv_bt_hci_destroy(HvBtHci *b) {
    if (!b) return;
    pthread_mutex_destroy(&b->mu);
    free(b);
}

void hv_bt_hci_reset(HvBtHci *b) {
    if (!b) return;
    HvBtTransport t;
    pthread_mutex_lock(&b->mu);
    t = b->transport;
    b->adv_enabled = 0;
    b->scan_enabled = 0;
    b->adv_len = 0;
    b->scan_rsp_len = 0;
    b->pending_create_handle = 0;
    b->event_head = b->event_tail = 0;
    b->acl_head = b->acl_tail = 0;
    b->events_dropped = 0; /* the only thing that resets this counter */
    bt_default_masks_locked(b);
    pthread_mutex_unlock(&b->mu);
    /* Stop the host radio outside the lock: the callbacks can call back in. */
    if (t.advertise_stop) t.advertise_stop(t.opaque);
    if (t.scan_stop) t.scan_stop(t.opaque);
}

void hv_bt_hci_set_transport(HvBtHci *b, const HvBtTransport *t) {
    if (!b) return;
    pthread_mutex_lock(&b->mu);
    b->transport = t ? *t : (HvBtTransport){0};
    pthread_mutex_unlock(&b->mu);
}

/* Actions the command handler wants the caller to take on the transport
   after dropping the lock (callbacks can call back into this file). */
enum bt_action { ACT_NONE, ACT_ADV_START, ACT_ADV_STOP, ACT_SCAN_START, ACT_SCAN_STOP, ACT_CONNECT };

HvBtHciStats hv_bt_hci_stats(HvBtHci *b) {
    HvBtHciStats s = {0};
    if (!b) return s;
    pthread_mutex_lock(&b->mu);
    s.commands = b->commands;
    s.events_sent = b->events_sent;
    s.events_dropped = b->events_dropped;
    s.acl_out = b->acl_out;
    s.acl_dropped = b->acl_dropped;
    pthread_mutex_unlock(&b->mu);
    return s;
}

int hv_bt_hci_command(HvBtHci *b, const uint8_t *pkt, size_t len) {
    if (!b || !pkt || len < 3) return -1;
    uint16_t opcode = (uint16_t)(pkt[0] | pkt[1] << 8);
    uint8_t plen = pkt[2];
    if (len < 3u + plen) return -1;
    const uint8_t *p = pkt + 3;
    b->commands++;

    enum bt_action act = ACT_NONE;
    int scan_filter = 0; /* LE Set Scan Enable's Filter Duplicates byte */
    pthread_mutex_lock(&b->mu);
    switch (opcode) {
    case OP_RESET: {
        /* Reset first, then answer: the guest expects a clean controller. */
        b->adv_enabled = 0;
        b->scan_enabled = 0;
        b->adv_len = 0;
        b->scan_rsp_len = 0;
        b->pending_create_handle = 0;
        b->event_head = b->event_tail = 0;
        b->acl_head = b->acl_tail = 0;
        b->events_dropped = 0; /* the only thing that resets this counter */
        bt_default_masks_locked(b);
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        act = ACT_ADV_STOP; /* tail stops advertising and scanning both */
        break;
    }
    case OP_SET_EVENT_MASK:
        if (plen >= 8) memcpy(b->event_mask, p, 8);
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_SET_EVENT_MASK_PAGE2:
        if (plen >= 8) memcpy(b->event_mask_page2, p, 8);
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_SET_EVENT_FILTER:
    case OP_HOST_BUFFER_SIZE:
    case OP_HOST_NUM_COMPLETED_PACKETS:
    case OP_SET_CONTROLLER_TO_HOST_FLOW:
        /* Bring-up knobs the guest sets and never reads back for a
           decision in Phase 1: accept, do nothing. (Host Buffer Size
           and flow control describe the host's buffers, not ours.) */
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_READ_LE_HOST_SUPPORTED: {
        uint8_t r[2] = {b->le_host_supported, b->le_simul_host};
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    case OP_WRITE_LE_HOST_SUPPORTED:
        if (plen >= 2) {
            b->le_host_supported = p[0];
            b->le_simul_host = p[1];
        }
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_READ_LOCAL_VERSION: {
        /* status, HCI version 6 (BT 4.0), HCI revision 1, LMP version 6,
           manufacturer 0x000a (CSR), LMP subversion 0. */
        uint8_t r[8] = {6, 1, 0, 6, 0x0a, 0x00, 0, 0};
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    case OP_READ_LOCAL_COMMANDS: {
        /* 64 bytes, one bit per command, exactly the commands this core
           implements -- and nothing else. An all-ones bitmap used to
           claim everything, so the guest's standard init sequence hit
           Unknown HCI Command on Set Event Mask, Host Buffer Size and
           friends, which can read as the controller being rejected.
           Positions are the Bluetooth spec's Supported Commands table,
           cross-checked against a btmon dump of a real CSR8510 (same
           chip, same HCI 4.0): e.g. Set Event Mask is octet 5 bit 6,
           Reset octet 5 bit 7, Host Buffer Size octet 10 bit 6,
           Write LE Host Supported octet 24 bit 6, LE Set Event Mask
           octet 25 bit 0. One deliberate match to the real CSR: the
           bit for Read Local Supported Commands itself (octet 14
           bit 4) stays clear -- the real CSR8510 does not claim it
           either, yet answers the command, as this core does. */
        static const uint8_t bits[][2] = {
            {5, 6},  /* Set Event Mask */
            {5, 7},  /* Reset */
            {6, 0},  /* Set Event Filter */
            {7, 0},  /* Write Local Name */
            {7, 1},  /* Read Local Name */
            {7, 5},  /* Write Page Timeout */
            {7, 7},  /* Write Scan Enable */
            {9, 0},  /* Read Class of Device */
            {9, 1},  /* Write Class of Device */
            {10, 5}, /* Set Controller To Host Flow Control */
            {10, 6}, /* Host Buffer Size */
            {10, 7}, /* Host Number Of Completed Packets */
            {12, 7}, /* Write Inquiry Mode */
            {14, 3}, /* Read Local Version Information */
            {14, 5}, /* Read Local Supported Features */
            {14, 6}, /* Read Local Extended Features */
            {14, 7}, /* Read Buffer Size */
            {15, 1}, /* Read BD ADDR */
            {22, 2}, /* Set Event Mask Page 2 */
            {24, 5}, /* Read LE Host Supported */
            {24, 6}, /* Write LE Host Supported */
            {25, 0}, /* LE Set Event Mask */
            {25, 1}, /* LE Read Buffer Size */
            {25, 2}, /* LE Read Local Supported Features */
            {25, 4}, /* LE Set Random Address */
            {25, 5}, /* LE Set Advertising Parameters */
            {25, 7}, /* LE Set Advertising Data */
            {26, 0}, /* LE Set Scan Response Data */
            {26, 1}, /* LE Set Advertise Enable */
            {26, 2}, /* LE Set Scan Parameters */
            {26, 3}, /* LE Set Scan Enable */
            {26, 4}, /* LE Create Connection */
            {26, 5}, /* LE Create Connection Cancel */
            {26, 6}, /* LE Read White List Size */
            {26, 7}, /* LE Clear White List */
            {27, 0}, /* LE Add Device To White List */
            {27, 1}, /* LE Remove Device From White List */
            {27, 3}, /* LE Set Host Channel Classification */
            {28, 3}, /* LE Read Supported States */
        };
        uint8_t r[64];
        memset(r, 0, sizeof r);
        for (size_t i = 0; i < sizeof bits / sizeof bits[0]; i++)
            r[bits[i][0]] |= (uint8_t)(1u << bits[i][1]);
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    case OP_READ_LOCAL_FEATURES: {
        /* Phase 1 advertises no classic optional features: the radio
           underneath is BLE-only, so claiming e.g. SCO audio would be
           a promise the transport cannot keep. */
        uint8_t r[8] = {0};
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    case OP_READ_LOCAL_EXTENDED_FEATURES: {
        /* Page 0 only: the extended features are the same all-zero
           set as Read Local Features, and page 0 is the last page.
           Any other page is Invalid HCI Command Parameters. */
        if (plen >= 1 && p[0] == 0) {
            uint8_t r[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
            cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        } else {
            cmd_complete_locked(b, opcode, HCI_INVALID_PARAMS, NULL, 0);
        }
        break;
    }
    case OP_READ_BUFFER_SIZE: {
        /* ACL 1021 bytes / 10 packets, SCO 64 bytes / 10 packets. */
        uint8_t r[7] = {0xfd, 0x03, 64, 10, 0, 10, 0};
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    case OP_READ_BD_ADDR:
        cmd_complete_locked(b, opcode, HCI_SUCCESS, b->bd_addr, 6);
        break;
    case OP_READ_LOCAL_NAME:
        cmd_complete_locked(b, opcode, HCI_SUCCESS, b->local_name, sizeof b->local_name);
        break;
    case OP_WRITE_LOCAL_NAME:
        if (plen >= 1) {
            size_t n = plen < sizeof b->local_name ? plen : sizeof b->local_name;
            memcpy(b->local_name, p, n);
            if (n < sizeof b->local_name) memset(b->local_name + n, 0, sizeof b->local_name - n);
        }
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_WRITE_SCAN_ENABLE:
    case OP_WRITE_CLASS_OF_DEVICE:
    case OP_WRITE_PAGE_TIMEOUT:
    case OP_WRITE_INQUIRY_MODE:
        /* Classic bring-up knobs the guest sets and never reads back
           for a decision in Phase 1: accept, do nothing. */
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_READ_CLASS_OF_DEVICE: {
        uint8_t r[3] = {0, 0, 0};
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    case OP_LE_SET_EVENT_MASK:
        if (plen >= 8) memcpy(b->le_event_mask, p, 8);
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_LE_READ_BUFFER_SIZE: {
        uint8_t r[3] = {27, 10, 0}; /* LE ACL 27 bytes, 10 packets */
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    case OP_LE_READ_LOCAL_FEATURES: {
        /* bit 0 encryption, bit 1 connection parameters request,
           bit 2 extended reject indication, bit 3 slave-initiated
           features exchange, bit 4 LE ping. */
        uint8_t r[8] = {0x1f, 0, 0, 0, 0, 0, 0, 0};
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    case OP_LE_SET_RANDOM_ADDRESS:
        /* Accepted; Phase 1 always advertises/scans with the public
           address, so the random address is recorded nowhere. */
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_LE_SET_ADV_PARAMS:
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_LE_SET_ADV_DATA:
        if (plen >= 1) {
            uint8_t n = p[0];
            if (n > 31) n = 31;
            if (plen - 1 < n) n = (uint8_t)(plen - 1);
            memcpy(b->adv_data, p + 1, n);
            b->adv_len = n;
        }
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_LE_SET_SCAN_RSP_DATA:
        if (plen >= 1) {
            uint8_t n = p[0];
            if (n > 31) n = 31;
            if (plen - 1 < n) n = (uint8_t)(plen - 1);
            memcpy(b->scan_rsp, p + 1, n);
            b->scan_rsp_len = n;
        }
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_LE_SET_ADVERTISE_ENABLE:
        if (plen >= 1) {
            b->adv_enabled = p[0] != 0;
            act = b->adv_enabled ? ACT_ADV_START : ACT_ADV_STOP;
        }
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_LE_SET_SCAN_PARAMS:
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_LE_SET_SCAN_ENABLE:
        if (plen >= 1) {
            b->scan_enabled = p[0] != 0;
            /* Filter Duplicates is the second parameter. A one-byte
               packet is malformed but tolerated: duplicates allowed,
               as before. */
            scan_filter = plen >= 2 && p[1] != 0;
            act = b->scan_enabled ? ACT_SCAN_START : ACT_SCAN_STOP;
        }
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_LE_CREATE_CONNECTION: {
        /* 25 params; peer address type at +7, peer address at +8. A
           packet too short to hold the address is rejected outright
           instead of being treated as address zero. */
        if (plen < 14) {
            cmd_complete_locked(b, opcode, HCI_INVALID_PARAMS, NULL, 0);
            break;
        }
        uint8_t addr_type = p[7];
        const uint8_t *addr = p + 8;
        cmd_status_locked(b, opcode, HCI_SUCCESS);
        if (b->transport.connect) {
            memcpy(b->pending_create_addr, addr, 6);
            b->pending_create_addr_type = addr_type;
            b->pending_create_handle = 1; /* filled in by the completion call */
            act = ACT_CONNECT;
        } else {
            /* No transport is plugged in (Phase 1 has no ATT layer to
               back a connection with): say so at once, with Page
               Timeout, rather than leaving the guest waiting on a
               connection that will never complete. */
            le_connection_complete_locked(b, HCI_PAGE_TIMEOUT, 0, addr_type, addr);
        }
        break;
    }
    case OP_LE_CREATE_CONNECTION_CANCEL:
        if (b->pending_create_handle) {
            uint8_t addr_type = b->pending_create_addr_type;
            uint8_t addr[6];
            memcpy(addr, b->pending_create_addr, 6);
            b->pending_create_handle = 0;
            cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
            le_connection_complete_locked(b, HCI_UNKNOWN_CONN_ID, 0, addr_type, addr);
        } else {
            cmd_complete_locked(b, opcode, HCI_COMMAND_DISALLOWED, NULL, 0);
        }
        break;
    case OP_LE_READ_WHITE_LIST_SIZE: {
        uint8_t r[1] = {8};
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    case OP_LE_CLEAR_WHITE_LIST:
    case OP_LE_ADD_WHITE_LIST:
    case OP_LE_REMOVE_WHITE_LIST:
    case OP_LE_SET_HOST_CHANNEL_CLASS:
        cmd_complete_locked(b, opcode, HCI_SUCCESS, NULL, 0);
        break;
    case OP_LE_READ_SUPPORTED_STATES: {
        uint8_t r[8] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x07};
        cmd_complete_locked(b, opcode, HCI_SUCCESS, r, sizeof r);
        break;
    }
    default:
        bt_log_unhandled(opcode);
        cmd_complete_locked(b, opcode, HCI_UNKNOWN_COMMAND, NULL, 0);
        break;
    }
    HvBtTransport t = b->transport;
    uint8_t adv[31], rsp[31];
    uint8_t adv_len = b->adv_len, rsp_len = b->scan_rsp_len;
    memcpy(adv, b->adv_data, adv_len);
    memcpy(rsp, b->scan_rsp, rsp_len);
    uint8_t conn_addr[6];
    uint8_t conn_addr_type = b->pending_create_addr_type;
    memcpy(conn_addr, b->pending_create_addr, 6);
    pthread_mutex_unlock(&b->mu);

    switch (act) {
    case ACT_ADV_START:
        if (t.advertise_start) t.advertise_start(t.opaque, adv, adv_len, rsp, rsp_len);
        break;
    case ACT_ADV_STOP:
        if (t.advertise_stop) t.advertise_stop(t.opaque);
        if (opcode == OP_RESET && t.scan_stop) t.scan_stop(t.opaque);
        break;
    case ACT_NONE:
        /* HCI Reset with no advertise callback still has to stop a scan. */
        if (opcode == OP_RESET && t.scan_stop) t.scan_stop(t.opaque);
        break;
    case ACT_SCAN_START:
        if (t.scan_start) t.scan_start(t.opaque, scan_filter);
        break;
    case ACT_SCAN_STOP:
        if (t.scan_stop) t.scan_stop(t.opaque);
        break;
    case ACT_CONNECT:
        if (t.connect) t.connect(t.opaque, conn_addr, conn_addr_type);
        break;
    default:
        break;
    }
    return 0;
}

int hv_bt_hci_acl_out(HvBtHci *b, const uint8_t *pkt, size_t len) {
    if (!b || !pkt || len < 4) return -1;
    uint16_t handle = (uint16_t)(pkt[0] | (pkt[1] & 0x0f) << 8);
    b->acl_out++;
    pthread_mutex_lock(&b->mu);
    /* Phase 1 drops the payload (no L2CAP endpoint yet), but the guest
       must still hear that the packet completed, or its ACL queue stalls. */
    uint8_t ev[7] = {0x13, 5, 1, (uint8_t)(handle & 0xff), (uint8_t)(handle >> 8), 1, 0};
    queue_event_locked(b, ev, sizeof ev);
    b->acl_dropped++;
    pthread_mutex_unlock(&b->mu);
    return 0;
}

void hv_bt_hci_le_report(HvBtHci *b, const uint8_t addr[6], uint8_t addr_type,
                         int8_t rssi, const uint8_t *adv, uint8_t adv_len) {
    if (!b || !addr) return;
    pthread_mutex_lock(&b->mu);
    if (!b->scan_enabled) {
        pthread_mutex_unlock(&b->mu);
        return;
    }
    if (adv_len > 31) adv_len = 31;
    /* LE Advertising Report: [num_reports=1, event_type=ADV_IND,
       addr_type, addr, data_len, data, rssi]. */
    uint8_t p[1 + 1 + 1 + 6 + 1 + 31 + 1];
    size_t n = 0;
    p[n++] = 1;
    p[n++] = 0x00; /* ADV_IND */
    p[n++] = addr_type;
    memcpy(p + n, addr, 6);
    n += 6;
    p[n++] = adv_len;
    if (adv_len && adv) memcpy(p + n, adv, adv_len);
    n += adv_len;
    p[n++] = (uint8_t)rssi;
    le_meta_locked(b, 0x02, p, n);
    pthread_mutex_unlock(&b->mu);
}

void hv_bt_hci_le_connection_complete(HvBtHci *b, uint8_t status, uint16_t handle,
                                      uint8_t addr_type, const uint8_t addr[6]) {
    if (!b || !addr) return;
    pthread_mutex_lock(&b->mu);
    b->pending_create_handle = 0;
    le_connection_complete_locked(b, status, handle, addr_type, addr);
    pthread_mutex_unlock(&b->mu);
}

int hv_bt_hci_acl_inject(HvBtHci *b, const uint8_t *pkt, size_t len) {
    if (!b || !pkt || len < 4 || len > HV_BT_ACL_MAX) return -1;
    pthread_mutex_lock(&b->mu);
    if (b->acl_tail - b->acl_head >= HV_BT_ACL_QUEUE) {
        pthread_mutex_unlock(&b->mu);
        return -1;
    }
    unsigned at = b->acl_tail % HV_BT_ACL_QUEUE;
    memcpy(b->acl[at], pkt, len);
    b->acl_len[at] = (uint16_t)len;
    b->acl_tail++;
    pthread_mutex_unlock(&b->mu);
    return 0;
}

int hv_bt_hci_poll_event(HvBtHci *b, uint8_t *buf, size_t max_len) {
    if (!b || !buf) return 0;
    pthread_mutex_lock(&b->mu);
    if (b->event_head == b->event_tail) {
        pthread_mutex_unlock(&b->mu);
        return 0;
    }
    unsigned at = b->event_head % HV_BT_EVENTS;
    int len = b->event_len[at];
    if ((size_t)len > max_len) len = (int)max_len;
    memcpy(buf, b->events[at], (size_t)len);
    b->event_head++;
    pthread_mutex_unlock(&b->mu);
    return len;
}

int hv_bt_hci_poll_acl(HvBtHci *b, uint8_t *buf, size_t max_len) {
    if (!b || !buf) return 0;
    pthread_mutex_lock(&b->mu);
    if (b->acl_head == b->acl_tail) {
        pthread_mutex_unlock(&b->mu);
        return 0;
    }
    unsigned at = b->acl_head % HV_BT_ACL_QUEUE;
    int len = b->acl_len[at];
    if ((size_t)len > max_len) len = (int)max_len;
    memcpy(buf, b->acl[at], (size_t)len);
    b->acl_head++;
    pthread_mutex_unlock(&b->mu);
    return len;
}
