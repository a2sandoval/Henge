/* Byte-level LE advertising packet building, for the Bluetooth bridge.
 *
 * The guest's HCI core speaks raw advertising bytes; the host's
 * CoreBluetooth speaks dictionaries. This file is the translation
 * between the two, in plain C so the unit tests can cover it on any
 * machine (ios/Henge/Native/henge-bt.m only converts CoreBluetooth
 * objects into these inputs).
 *
 * Byte order: UUIDs arrive in CBUUID.data order, which is big-endian
 * (0x180D is <18 0d>), and BLE advertising data is little-endian on
 * the air, so every UUID is reversed before it goes into the packet.
 * The reverse direction (guest packet -> dictionary) parses
 * little-endian already; the asymmetry is what caught this.
 *
 * Packet budget: a legacy advertising packet is 31 bytes. Fields that
 * do not fit are skipped, except the name, which is shortened
 * (type 0x08) instead -- a long name used to be dropped entirely.
 * A UUID is never truncated mid-value.
 */

#ifndef HENGEVM_BT_ADV_H
#define HENGEVM_BT_ADV_H

#include <stddef.h>
#include <stdint.h>

/* One service-data entry: the service UUID (2 or 16 bytes, CBUUID.data
   big-endian order) and its payload. AD 0x16 (16-bit UUID) or 0x21
   (128-bit UUID). This is the field the hybrid (caBLE) flow needs: the
   phone's 0xFFF9 advertisement carries its 20-byte encrypted payload
   as service data, and the guest's bluetoothd cannot decrypt the
   advertisement without it. */
typedef struct {
    const uint8_t *uuid_be;
    size_t uuid_len; /* 2 or 16; any other length is skipped */
    const uint8_t *data;
    size_t data_len;
} HvBtServiceData;

/* Build a legacy LE advertising packet into out (31 bytes).
 *
 *  name: UTF-8 local name, or NULL. Fits whole -> AD 0x09 (complete);
 *    longer than the space left -> truncated to the space left as
 *    AD 0x08 (shortened); no room for even one byte -> omitted.
 *  uuids16_be: 16-bit service UUIDs in CBUUID.data (big-endian) order,
 *    two bytes each; uuids16_len is a byte count (an odd trailing byte
 *    is ignored). All of them in one AD 0x03 field, or the field is
 *    omitted if the whole list does not fit.
 *  uuids128_be: 128-bit service UUIDs in CBUUID.data order, sixteen
 *    bytes each; uuids128_len is a byte count (a trailing partial UUID
 *    is ignored). All fit -> one AD 0x07 field; only some fit -> the
 *    fitting prefix as AD 0x06 (incomplete); none fit -> omitted.
 *  mfr: manufacturer data, or NULL. One AD 0xff field, omitted if it
 *    does not fit (kept for the discovery direction; the advertising
 *    direction drops it before it gets here, because iOS does).
 *  tx_power: TX power level, or NULL to omit the AD 0x0a field.
 *  svc: service-data entries, or NULL. One AD 0x16 / 0x21 field each,
 *    UUID reversed to little-endian with the payload after it, omitted
 *    when it does not fit. They go in after the UUID lists and before
 *    manufacturer data and TX power, so the payload the guest needs is
 *    not crowded out by them. A long name can still crowd service data
 *    out (the name shortens to fill the space left) -- the caBLE
 *    advertisement carries no name, so that case does not arise there.
 *
 * Returns the packet length, 0..31. Always starts with the Flags
 * field (0x06: LE General Discoverable, BR/EDR not supported).
 */
size_t hv_bt_adv_build(uint8_t out[31], const uint8_t *name, size_t name_len,
                       const uint8_t *uuids16_be, size_t uuids16_len,
                       const uint8_t *uuids128_be, size_t uuids128_len,
                       const uint8_t *mfr, size_t mfr_len,
                       const int8_t *tx_power,
                       const HvBtServiceData *svc, size_t svc_count);

#endif
