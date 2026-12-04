/* devices/bt_hci.c: the virtual CSR8510 HCI controller. No USB, no radio:
   a fake transport records what the guest asked the host to do, and the
   test drives the HCI commands the guest sends at bring-up. */
#include "bt_hci.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int adv_starts, adv_stops, scan_starts, scan_stops;
static uint8_t last_adv[31];
static uint8_t last_adv_len;

static void fake_adv_start(void *opaque, const uint8_t *adv, uint8_t adv_len,
                           const uint8_t *scan_rsp, uint8_t scan_rsp_len) {
    (void)opaque; (void)scan_rsp; (void)scan_rsp_len;
    adv_starts++;
    last_adv_len = adv_len;
    if (adv_len) memcpy(last_adv, adv, adv_len);
}
static void fake_adv_stop(void *opaque) { (void)opaque; adv_stops++; }
static void fake_scan_start(void *opaque) { (void)opaque; scan_starts++; }
static void fake_scan_stop(void *opaque) { (void)opaque; scan_stops++; }

/* Send one HCI command, then drain the first event. Returns the event length. */
static int cmd(HvBtHci *b, uint16_t opcode, const uint8_t *params, uint8_t plen, uint8_t *ev) {
    uint8_t pkt[259];
    pkt[0] = (uint8_t)(opcode & 0xff);
    pkt[1] = (uint8_t)(opcode >> 8);
    pkt[2] = plen;
    if (plen) memcpy(pkt + 3, params, plen);
    CHECK(hv_bt_hci_command(b, pkt, 3u + plen) == 0);
    return hv_bt_hci_poll_event(b, ev, HV_BT_EVENT_MAX);
}

/* The first event must be Command Complete for opcode, with this status. */
static void expect_complete(uint8_t *ev, int len, uint16_t opcode, uint8_t status) {
    CHECK(len >= 6);
    CHECK(ev[0] == 0x0e);
    CHECK(ev[3] == (uint8_t)(opcode & 0xff) && ev[4] == (uint8_t)(opcode >> 8));
    CHECK(ev[5] == status);
}

int main(void) {
    static const uint8_t addr[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x02};
    HvBtHci *b = hv_bt_hci_create(addr);
    CHECK(b != NULL);
    /* Power-on mask defaults: classic all-on, LE 0x1f. */
    for (int i = 0; i < 8; i++) CHECK(b->event_mask[i] == 0xff);
    CHECK(((uint8_t *)b->le_event_mask)[0] == 0x1f);
    for (int i = 1; i < 8; i++) CHECK(((uint8_t *)b->le_event_mask)[i] == 0);
    HvBtTransport t = {.opaque = NULL, .advertise_start = fake_adv_start, .advertise_stop = fake_adv_stop,
                       .scan_start = fake_scan_start, .scan_stop = fake_scan_stop, .connect = NULL};
    hv_bt_hci_set_transport(b, &t);

    uint8_t ev[HV_BT_EVENT_MAX];
    int n;

    /* Bring-up: version, address, buffer sizes. */
    n = cmd(b, 0x1001, NULL, 0, ev);
    expect_complete(ev, n, 0x1001, 0);
    CHECK(n == 6 + 8 && ev[6] == 6 && ev[10] == 0x0a); /* HCI 4.0, manufacturer CSR */
    n = cmd(b, 0x1009, NULL, 0, ev);
    expect_complete(ev, n, 0x1009, 0);
    CHECK(n == 6 + 6 && memcmp(ev + 6, addr, 6) == 0);
    n = cmd(b, 0x1005, NULL, 0, ev);
    expect_complete(ev, n, 0x1005, 0);
    CHECK(n == 6 + 7 && ev[6] == 0xfd && ev[7] == 0x03); /* ACL 1021 */
    n = cmd(b, 0x2002, NULL, 0, ev);
    expect_complete(ev, n, 0x2002, 0);
    CHECK(n == 6 + 3 && ev[6] == 27); /* LE ACL 27 */
    n = cmd(b, 0x2003, NULL, 0, ev);
    expect_complete(ev, n, 0x2003, 0);
    CHECK(n == 6 + 8 && (ev[6] & 0x01)); /* LE encryption */
    n = cmd(b, 0x1002, NULL, 0, ev);
    expect_complete(ev, n, 0x1002, 0);
    CHECK(n == 6 + 64);

    /* The Supported Commands bitmap claims exactly what the core
       implements -- positions from the spec's table, cross-checked
       against a btmon dump of a real CSR8510. Bitmap byte i is ev[6+i]. */
#define CMD_BIT(o, bit) (ev[6 + (o)] & (1u << (bit)))
    CHECK(CMD_BIT(5, 6));  /* Set Event Mask */
    CHECK(CMD_BIT(5, 7));  /* Reset */
    CHECK(CMD_BIT(6, 0));  /* Set Event Filter */
    CHECK(CMD_BIT(7, 5));  /* Write Page Timeout */
    CHECK(CMD_BIT(7, 7));  /* Write Scan Enable */
    CHECK(CMD_BIT(9, 0));  /* Read Class of Device */
    CHECK(CMD_BIT(9, 1));  /* Write Class of Device */
    CHECK(CMD_BIT(10, 6)); /* Host Buffer Size */
    CHECK(CMD_BIT(12, 7)); /* Write Inquiry Mode */
    CHECK(CMD_BIT(14, 3)); /* Read Local Version Information */
    CHECK(CMD_BIT(14, 5)); /* Read Local Supported Features */
    CHECK(CMD_BIT(14, 6)); /* Read Local Extended Features */
    CHECK(CMD_BIT(14, 7)); /* Read Buffer Size */
    CHECK(CMD_BIT(15, 1)); /* Read BD ADDR */
    CHECK(CMD_BIT(24, 6)); /* Write LE Host Supported */
    CHECK(CMD_BIT(25, 0)); /* LE Set Event Mask */
    CHECK(CMD_BIT(26, 4)); /* LE Create Connection */
    CHECK(CMD_BIT(27, 3)); /* LE Set Host Channel Classification */
    CHECK(CMD_BIT(28, 3)); /* LE Read Supported States */
    CHECK(!CMD_BIT(0, 0));  /* Inquiry: not implemented */
    CHECK(!CMD_BIT(0, 4));  /* Create Connection (classic): not implemented */
    CHECK(!CMD_BIT(14, 4)); /* Read Local Supported Commands itself: clear,
                               matching the real CSR8510, which still answers it */
    CHECK(!CMD_BIT(25, 6)); /* LE Read Advertising TX Power: not implemented */
    CHECK(!CMD_BIT(27, 6)); /* LE Encrypt: not implemented */
#undef CMD_BIT

    /* The standard init sequence the guest's bluetoothd sends: every
       one of these used to answer Unknown HCI Command. */
    uint8_t mask8[8] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x11, 0x22};
    n = cmd(b, 0x0c01, mask8, sizeof mask8, ev); /* Set Event Mask */
    expect_complete(ev, n, 0x0c01, 0);
    CHECK(memcmp(b->event_mask, mask8, 8) == 0);
    uint8_t filter[1] = {0}; /* Set Event Filter: clear all filters */
    n = cmd(b, 0x0c05, filter, sizeof filter, ev);
    expect_complete(ev, n, 0x0c05, 0);
    uint8_t hostbuf[7] = {0x00, 0x04, 0x40, 0x0a, 0x00, 0x0a, 0x00}; /* Host Buffer Size */
    n = cmd(b, 0x0c33, hostbuf, sizeof hostbuf, ev);
    expect_complete(ev, n, 0x0c33, 0);
    uint8_t flow[1] = {0}; /* Set Controller To Host Flow Control: off */
    n = cmd(b, 0x0c31, flow, sizeof flow, ev);
    expect_complete(ev, n, 0x0c31, 0);
    uint8_t hnum[1] = {0}; /* Host Number Of Completed Packets: none */
    n = cmd(b, 0x0c35, hnum, sizeof hnum, ev);
    expect_complete(ev, n, 0x0c35, 0);
    uint8_t page2[8] = {0xaa, 0, 0, 0, 0, 0, 0, 0}; /* Set Event Mask Page 2 */
    n = cmd(b, 0x0c63, page2, sizeof page2, ev);
    expect_complete(ev, n, 0x0c63, 0);
    CHECK(b->event_mask_page2[0] == 0xaa);
    uint8_t lesup[2] = {1, 0}; /* Write LE Host Supported */
    n = cmd(b, 0x0c6d, lesup, sizeof lesup, ev);
    expect_complete(ev, n, 0x0c6d, 0);
    n = cmd(b, 0x0c6c, NULL, 0, ev); /* Read LE Host Supported */
    expect_complete(ev, n, 0x0c6c, 0);
    CHECK(n == 6 + 2 && ev[6] == 1 && ev[7] == 0);
    uint8_t page0[1] = {0}; /* Read Local Extended Features, page 0 */
    n = cmd(b, 0x1004, page0, sizeof page0, ev);
    expect_complete(ev, n, 0x1004, 0);
    CHECK(n == 6 + 10 && ev[6] == 0 && ev[7] == 0);
    for (int i = 0; i < 8; i++) CHECK(ev[8 + i] == 0);
    uint8_t page1[1] = {1}; /* ...page 1 does not exist */
    n = cmd(b, 0x1004, page1, sizeof page1, ev);
    expect_complete(ev, n, 0x1004, 0x12);

    /* Unknown command: the correct HCI reply, not a hang. */
    n = cmd(b, 0xffff, NULL, 0, ev);
    expect_complete(ev, n, 0xffff, 0x01);
    n = cmd(b, 0x0401, NULL, 0, ev); /* Inquiry: not implemented */
    expect_complete(ev, n, 0x0401, 0x01);

    /* LE advertising: data is stored, enabling calls the transport. */
    uint8_t adv_data[4] = {3, 0x02, 0x01, 0x06};
    n = cmd(b, 0x2008, adv_data, sizeof adv_data, ev);
    expect_complete(ev, n, 0x2008, 0);
    uint8_t on[1] = {1};
    n = cmd(b, 0x200a, on, 1, ev);
    expect_complete(ev, n, 0x200a, 0);
    CHECK(adv_starts == 1 && last_adv_len == 3 && last_adv[0] == 0x02);
    uint8_t off[1] = {0};
    n = cmd(b, 0x200a, off, 1, ev);
    expect_complete(ev, n, 0x200a, 0);
    CHECK(adv_stops == 1);

    /* LE scanning: the host's report becomes an LE Advertising Report. */
    n = cmd(b, 0x200c, on, 1, ev);
    expect_complete(ev, n, 0x200c, 0);
    CHECK(scan_starts == 1);
    static const uint8_t peer[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    uint8_t peer_adv[3] = {0x02, 0x01, 0x06};
    hv_bt_hci_le_report(b, peer, 0, -60, peer_adv, sizeof peer_adv);
    n = hv_bt_hci_poll_event(b, ev, sizeof ev);
    CHECK(n > 0 && ev[0] == 0x3e && ev[2] == 0x02); /* LE Meta, Advertising Report */
    CHECK(ev[3] == 1 && ev[5] == 0 && memcmp(ev + 6, peer, 6) == 0);
    CHECK(ev[12] == 3 && (int8_t)ev[n - 1] == -60);
    n = cmd(b, 0x200c, off, 1, ev);
    expect_complete(ev, n, 0x200c, 0);
    CHECK(scan_stops == 1);
    hv_bt_hci_le_report(b, peer, 0, -60, peer_adv, sizeof peer_adv);
    CHECK(hv_bt_hci_poll_event(b, ev, sizeof ev) == 0); /* not scanning: ignored */

    /* LE Create Connection with no connect transport: Command Status,
       then a failed Connection Complete -- the guest is told, not left waiting. */
    uint8_t cc_params[25] = {0};
    cc_params[7] = 0;
    memcpy(cc_params + 8, peer, 6);
    n = cmd(b, 0x200d, cc_params, sizeof cc_params, ev);
    CHECK(n == 6 && ev[0] == 0x0f && ev[2] == 0); /* Command Status, success */
    n = hv_bt_hci_poll_event(b, ev, sizeof ev);
    CHECK(n > 0 && ev[0] == 0x3e && ev[2] == 0x01 && ev[3] == 0x04); /* LE Connection Complete, Page Timeout */

    /* ACL out: payload dropped in Phase 1, but Number of Completed
       Packets is still queued or the guest's ACL queue stalls. */
    uint8_t acl[8] = {0x01, 0x00, 4, 0, 0x01, 0x02, 0x03, 0x04};
    CHECK(hv_bt_hci_acl_out(b, acl, sizeof acl) == 0);
    n = hv_bt_hci_poll_event(b, ev, sizeof ev);
    CHECK(n == 7 && ev[0] == 0x13 && ev[2] == 1 && ev[3] == 0x01);

    /* ACL inject / poll round-trips for the bulk IN endpoint. */
    CHECK(hv_bt_hci_acl_inject(b, acl, sizeof acl) == 0);
    uint8_t out[HV_BT_ACL_MAX];
    CHECK(hv_bt_hci_poll_acl(b, out, sizeof out) == (int)sizeof acl);
    CHECK(memcmp(out, acl, sizeof acl) == 0);
    CHECK(hv_bt_hci_poll_acl(b, out, sizeof out) == 0);

    /* Reset clears the queues and restores the mask defaults. */
    uint8_t zero8[8] = {0};
    n = cmd(b, 0x0c01, zero8, sizeof zero8, ev);
    expect_complete(ev, n, 0x0c01, 0);
    n = cmd(b, 0x2001, zero8, sizeof zero8, ev);
    expect_complete(ev, n, 0x2001, 0);
    n = cmd(b, 0x0c03, NULL, 0, ev);
    expect_complete(ev, n, 0x0c03, 0);
    CHECK(hv_bt_hci_poll_event(b, ev, sizeof ev) == 0);
    CHECK(adv_stops == 2 && scan_stops == 2); /* reset stops the radio */
    for (int i = 0; i < 8; i++) CHECK(b->event_mask[i] == 0xff);
    CHECK(((uint8_t *)b->le_event_mask)[0] == 0x1f);
    for (int i = 1; i < 8; i++) CHECK(((uint8_t *)b->le_event_mask)[i] == 0);

    hv_bt_hci_destroy(b);
    if (failures) {
        fprintf(stderr, "test_bt_hci: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_bt_hci: ok\n");
    return 0;
}
