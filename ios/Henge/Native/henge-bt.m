#import "henge-bt.h"

#import <CoreBluetooth/CoreBluetooth.h>
#import <Foundation/Foundation.h>
#import <uuid/uuid.h>

#include <stdio.h>

#include "bt_adv.h"
#include "bt_hci.h"
#include "vm.h"
#include "xhci.h"

/* The host radio for the guest's virtual CSR8510.
 *
 * What this is: a CoreBluetooth bridge for BLE discovery only.
 *  - Guest LE advertising -> CBPeripheralManager advertising.
 *  - Guest LE scanning -> CBCentralManager scanning, with what the host
 *    hears reported back as LE Advertising Reports.
 *
 * What it is not, and why:
 *  - iOS never exposes a BLE peripheral's real BD_ADDR to an app, so the
 *    addresses reported to the guest are synthetic: 0x02 (locally
 *    administered, unicast) plus five bytes hashed from the peripheral's
 *    CoreBluetooth identifier, stable for the session. They are real
 *    enough for the guest to list and show nearby devices, and they are
 *    NOT the devices' actual addresses.
 *  - A guest LE Create Connection *could* be mapped back: discovery
 *    hands the bridge a real CBPeripheral, so a
 *    synthetic-address-to-peripheral table would resolve it. What is
 *    missing is the ATT layer the guest speaks over L2CAP fixed
 *    channel 4 after connecting, so the HCI core still answers with
 *    a failed Connection Complete (Page Timeout) instead of
 *    pretending to connect. BLE connections, classic Bluetooth
 *    (audio, HID, file transfer over classic), and AirDrop are Phase 2
 *    or impossible on stock iOS -- see docs/bluetooth-airdrop.md. Do
 *    not "fix" this by inventing a connection: the guest would then
 *    try to use an ACL handle that has no peer.
 *  - CoreBluetooth calls must happen on the main queue (the managers
 *    are created with queue:nil, i.e. the main queue). The HCI core
 *    calls the transport from the guest CPU thread, so every callback
 *    below hops to the main queue first. hv_bt_hci_le_report is
 *    thread-safe and is called from the delegate callbacks on the main
 *    queue.
 *
 * This file is app-target only (ios/project.yml compiles Henge/Native
 * into the app, not into libhengevm.a), so the Mac command-line tool
 * and the Mac tests never link CoreBluetooth.
 */

@interface HengeBTBridge : NSObject <CBCentralManagerDelegate, CBPeripheralManagerDelegate>
@property (nonatomic) HvBtHci *bt;
@property (nonatomic, strong) CBCentralManager *central;
@property (nonatomic, strong) CBPeripheralManager *peripheral;
@property (nonatomic) BOOL wantScan;
/* The guest's Filter Duplicates byte from LE Set Scan Enable, so a
   scan restarted when Bluetooth powers on late keeps the setting. */
@property (nonatomic) BOOL filterDuplicates;
@property (nonatomic, strong) NSDictionary<NSString *, id> *pendingAdvertisement;
/* Last LE Advertising Report forwarded per peripheral, for the 1-second
   rate limit in didDiscoverPeripheral (below). Main queue only. */
@property (nonatomic, strong) NSMutableDictionary<NSUUID *, NSDate *> *lastReport;
@end

static HengeBTBridge *sharedBridge(void) {
    static HengeBTBridge *bridge;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ bridge = [[HengeBTBridge alloc] init]; });
    return bridge;
}

/* --- advertisement data: CoreBluetooth dict <-> raw BLE bytes --- */

/* Discovery direction: the host's advertisement dictionary becomes the
   raw 31-byte packet the guest sees. The byte work lives in
   devices/bt_adv.c (plain C, unit-tested); this only converts
   CoreBluetooth objects into its inputs. UUIDs arrive in CBUUID.data
   (big-endian) order and are reversed to little-endian by the builder. */
static NSData *bt_adv_data_from_dictionary(NSDictionary<NSString *, id> *adv) {
    uint8_t out[31];
    NSString *name = adv[CBAdvertisementDataLocalNameKey];
    NSData *nameData = [name isKindOfClass:[NSString class]]
        ? [name dataUsingEncoding:NSUTF8StringEncoding] : nil;
    NSArray<CBUUID *> *services = adv[CBAdvertisementDataServiceUUIDsKey];
    NSMutableData *uuid16 = [NSMutableData data];
    NSMutableData *uuid128 = [NSMutableData data];
    if ([services isKindOfClass:[NSArray class]]) {
        for (CBUUID *uuid in services) {
            NSData *d = uuid.data;
            if (d.length == 2) [uuid16 appendData:d];
            else if (d.length == 16) [uuid128 appendData:d];
        }
    }
    NSData *mfr = adv[CBAdvertisementDataManufacturerDataKey];
    if (![mfr isKindOfClass:[NSData class]]) mfr = nil;
    NSNumber *tx = adv[CBAdvertisementDataTxPowerLevelKey];
    int8_t power = 0;
    const int8_t *txp = NULL;
    if ([tx isKindOfClass:[NSNumber class]]) {
        power = (int8_t)tx.intValue;
        txp = &power;
    }
    /* Service data (AD 0x16 / 0x21): the payload the guest needs, and
       the field this used to drop. The hybrid (caBLE) advertisement
       is a 16-bit service UUID (0xFFF9) plus a 20-byte encrypted
       payload as service data; without the payload the guest sees
       the UUID but cannot decrypt the advertisement, so the phone
       stays stuck on "scanning". The entries point into the
       dictionary's objects and are only read during the build below. */
    NSDictionary<CBUUID *, NSData *> *svcData = adv[CBAdvertisementDataServiceDataKey];
    HvBtServiceData svc[4];
    size_t svc_count = 0;
    if ([svcData isKindOfClass:[NSDictionary class]]) {
        for (CBUUID *uuid in svcData) {
            NSData *data = svcData[uuid];
            NSData *udata = uuid.data;
            if (![data isKindOfClass:[NSData class]] || !udata) continue;
            if (svc_count >= sizeof svc / sizeof svc[0]) break;
            svc[svc_count].uuid_be = udata.bytes;
            svc[svc_count].uuid_len = udata.length;
            svc[svc_count].data = data.bytes;
            svc[svc_count].data_len = data.length;
            svc_count++;
        }
    }
    size_t len = hv_bt_adv_build(out,
                                 nameData.bytes, nameData.length,
                                 uuid16.bytes, uuid16.length,
                                 uuid128.bytes, uuid128.length,
                                 mfr.bytes, mfr.length,
                                 txp,
                                 svc, svc_count);
    return [NSData dataWithBytes:out length:len];
}

static NSDictionary<NSString *, id> *bt_dictionary_from_adv_data(const uint8_t *adv, uint8_t adv_len,
                                                                  const uint8_t *scan_rsp, uint8_t scan_rsp_len) {
    NSMutableDictionary<NSString *, id> *dict = [NSMutableDictionary dictionary];
    /* Parse both the advertising packet and the scan response: the name
       usually lives in the response, the services in the packet. */
    const uint8_t *packets[2] = {adv, scan_rsp};
    uint8_t lens[2] = {adv_len, scan_rsp_len};
    NSMutableArray<CBUUID *> *services = [NSMutableArray array];
    for (int k = 0; k < 2; k++) {
        const uint8_t *p = packets[k];
        uint8_t n = lens[k];
        uint8_t i = 0;
        while (i + 1 < n) {
            uint8_t field_len = p[i];
            if (field_len == 0 || i + 1 + field_len > n) break;
            uint8_t type = p[i + 1];
            const uint8_t *data = p + i + 2;
            uint8_t data_len = (uint8_t)(field_len - 1);
            if ((type == 0x08 || type == 0x09) && !dict[CBAdvertisementDataLocalNameKey]) {
                NSString *name = [[NSString alloc] initWithBytes:data length:data_len encoding:NSUTF8StringEncoding];
                if (name) dict[CBAdvertisementDataLocalNameKey] = name;
            } else if (type == 0x02 || type == 0x03) {
                /* 16-bit service UUIDs (incomplete / complete list). On the air they are
                   little-endian; CBUUID.data is big-endian (0x180D is <18 0d>), so swap.
                   (CBUUID has no 16-bit factory: UUIDWithData: takes 2, 4 or 16 bytes.) */
                for (uint8_t j = 0; j + 1 < data_len; j += 2) {
                    const uint8_t be[2] = {data[j + 1], data[j]};
                    [services addObject:[CBUUID UUIDWithData:[NSData dataWithBytes:be length:2]]];
                }
            } else if (type == 0x06 || type == 0x07) {
                /* 128-bit service UUIDs (incomplete / complete list; hv_bt_adv_build emits 0x06
                   when only a prefix fits). Same swap, sixteen bytes. */
                for (uint8_t j = 0; j + 15 < data_len; j += 16) {
                    uint8_t be[16];
                    for (int k = 0; k < 16; k++) be[k] = data[j + 15 - k];
                    [services addObject:[CBUUID UUIDWithData:[NSData dataWithBytes:be length:16]]];
                }
            }
            /* Manufacturer data (0xff) is deliberately not carried over:
               startAdvertising drops it (see the note at the end of
               this function). The scan direction keeps it -- discovery
               data does include manufacturer data. */
            i += (uint8_t)(1 + field_len);
        }
    }
    if (services.count) dict[CBAdvertisementDataServiceUUIDsKey] = services;
    /* That is all iOS will send: CBPeripheralManager advertising honours
       only the local name and the service UUIDs. Manufacturer data (and
       anything else the guest put in its packet) is silently dropped by
       startAdvertising -- "The advertisement key 'Manufacturer Data' is
       not allowed in CoreBluetooth" -- so it is left out here rather
       than pretending the guest's full packet goes out. What nearby
       devices see is the guest's name and service UUIDs. */
    return dict;
}

/* --- transport callbacks (called from the guest CPU thread) --- */

static void bt_adv_start(void *opaque, const uint8_t *adv, uint8_t adv_len,
                         const uint8_t *scan_rsp, uint8_t scan_rsp_len) {
    HengeBTBridge *bridge = (__bridge HengeBTBridge *)opaque;
    NSDictionary *dict = bt_dictionary_from_adv_data(adv, adv_len, scan_rsp, scan_rsp_len);
    dispatch_async(dispatch_get_main_queue(), ^{
        /* A stale callback can land after detach (the guest CPU thread
           read the transport before detach cleared it): never restart
           advertising or scanning for a core that is gone. */
        if (!bridge.bt) return;
        bridge.pendingAdvertisement = dict;
        if (bridge.peripheral.state == CBManagerStatePoweredOn) [bridge.peripheral startAdvertising:dict];
    });
}

static void bt_adv_stop(void *opaque) {
    HengeBTBridge *bridge = (__bridge HengeBTBridge *)opaque;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!bridge.bt) return;
        bridge.pendingAdvertisement = nil;
        [bridge.peripheral stopAdvertising];
    });
}

static void bt_scan_start(void *opaque, int filter_duplicates) {
    HengeBTBridge *bridge = (__bridge HengeBTBridge *)opaque;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!bridge.bt) return;
        bridge.wantScan = YES;
        bridge.filterDuplicates = filter_duplicates != 0;
        if (bridge.central.state == CBManagerStatePoweredOn)
            [bridge.central scanForPeripheralsWithServices:nil
                                                   options:@{CBCentralManagerScanOptionAllowDuplicatesKey: bridge.filterDuplicates ? @NO : @YES}];
    });
}

static void bt_scan_stop(void *opaque) {
    HengeBTBridge *bridge = (__bridge HengeBTBridge *)opaque;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!bridge.bt) return;
        bridge.wantScan = NO;
        [bridge.central stopScan];
    });
}

@implementation HengeBTBridge

- (void)attach:(HvBtHci *)bt {
    /* Always (re)set the transport, even for the same pointer: if the
       allocator reused the address for a new core after a session, an
       early return here would leave the new core with no transport.
       If this replaces a different live core, clear its transport
       first so its callbacks cannot reach the bridge afterwards. */
    if (self.bt && self.bt != bt) hv_bt_hci_set_transport(self.bt, NULL);
    self.bt = bt;
    if (!self.central) self.central = [[CBCentralManager alloc] initWithDelegate:self queue:nil];
    if (!self.peripheral) self.peripheral = [[CBPeripheralManager alloc] initWithDelegate:self queue:nil];
    if (!self.lastReport) self.lastReport = [NSMutableDictionary dictionary];
    HvBtTransport t = {.opaque = (__bridge void *)self,
                       .advertise_start = bt_adv_start, .advertise_stop = bt_adv_stop,
                       .scan_start = bt_scan_start, .scan_stop = bt_scan_stop,
                       .connect = NULL /* see the header comment: no BD_ADDR mapping */};
    hv_bt_hci_set_transport(bt, &t);
    fprintf(stderr, "henge: bluetooth bridge attached\n");
}

- (void)detach {
    if (!self.bt) return;
    /* Clear the transport synchronously: the caller (henge-vm.c's
       destroy path) frees the core right after this returns, and a
       discovery arriving in between would call into freed memory.
       The CoreBluetooth stops hop to the main queue -- the managers
       were created there, and detach can run on the VM thread. */
    hv_bt_hci_set_transport(self.bt, NULL);
    self.bt = NULL;
    self.wantScan = NO;
    self.pendingAdvertisement = nil;
    [self.lastReport removeAllObjects];
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.central stopScan];
        [self.peripheral stopAdvertising];
    });
}

/* One line for Settings: what the bridge can see right now. Read when
   the view renders; reopening Settings refreshes it. */
- (NSString *)status {
    if (!self.bt) return @"Not attached yet — start a Mac with Bluetooth on";
    CBManagerState cs = self.central.state, ps = self.peripheral.state;
    if (cs == CBManagerStateUnauthorized || ps == CBManagerStateUnauthorized)
        return @"Bluetooth permission denied — allow it in iOS Settings";
    if (cs == CBManagerStatePoweredOff || ps == CBManagerStatePoweredOff)
        return @"Bluetooth is off in iOS Settings";
    if (cs == CBManagerStatePoweredOn && ps == CBManagerStatePoweredOn)
        return @"On — the Mac can discover nearby BLE devices";
    return @"Waiting for Bluetooth…";
}

/* A synthetic, session-stable address for a discovered peripheral:
   0x02 plus five bytes of its CoreBluetooth identifier. iOS hides the
   real BLE address, so this is the only address the guest can ever see
   for a nearby device -- and the reason connections cannot be made. */
- (void)syntheticAddressForPeripheral:(CBPeripheral *)peripheral into:(uint8_t[6])addr {
    uuid_t uuid;
    [peripheral.identifier getUUIDBytes:uuid];
    addr[0] = 0x02;
    for (int i = 0; i < 5; i++) addr[1 + i] = uuid[i];
}

#pragma mark - CBCentralManagerDelegate

- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    if (central.state == CBManagerStatePoweredOn && self.wantScan)
        [central scanForPeripheralsWithServices:nil
                                        options:@{CBCentralManagerScanOptionAllowDuplicatesKey: self.filterDuplicates ? @NO : @YES}];
}

- (void)centralManager:(CBCentralManager *)central
     didDiscoverPeripheral:(CBPeripheral *)peripheral
         advertisementData:(NSDictionary<NSString *, id> *)advertisementData
                      RSSI:(NSNumber *)RSSI {
    (void)central;
    if (!self.bt || RSSI.intValue == 127) return;
    /* With AllowDuplicatesKey the same peripheral is reported on every
       advertisement, several times a second, into a 64-slot event
       queue the guest drains at its own pace. One report per peripheral
       per second is plenty for a discovery list. */
    NSDate *now = [NSDate date];
    NSDate *last = self.lastReport[peripheral.identifier];
    if (last && [now timeIntervalSinceDate:last] < 1.0) return;
    self.lastReport[peripheral.identifier] = now;
    uint8_t addr[6];
    [self syntheticAddressForPeripheral:peripheral into:addr];
    NSData *adv = bt_adv_data_from_dictionary(advertisementData);
    hv_bt_hci_le_report(self.bt, addr, 0, (int8_t)RSSI.intValue,
                        adv.bytes, (uint8_t)adv.length);
}

#pragma mark - CBPeripheralManagerDelegate

- (void)peripheralManagerDidUpdateState:(CBPeripheralManager *)peripheral {
    if (peripheral.state == CBManagerStatePoweredOn && self.pendingAdvertisement)
        [peripheral startAdvertising:self.pendingAdvertisement];
}

@end

void henge_bt_attach(void) {
    HvVmapple *board = hv_vm_board();
    if (!board || !board->usb) return;
    HvBtHci *bt = hv_xhci_bt(board->usb);
    if (!bt) return; /* HV_NO_BT=1 */
    [sharedBridge() attach:bt];
}

void henge_bt_detach(void) {
    [sharedBridge() detach];
}

const char *henge_bt_status(void) {
    return [[sharedBridge() status] UTF8String];
}
