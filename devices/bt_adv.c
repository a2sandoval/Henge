#include "bt_adv.h"

#include <string.h>

/* One TLV field into a 31-byte advertising packet. Returns 0 when full. */
static int adv_put(uint8_t *out, size_t *len, uint8_t type, const void *data, size_t n) {
    if (*len + 2 + n > 31) return 0;
    out[*len] = (uint8_t)(n + 1);
    out[*len + 1] = type;
    if (n) memcpy(out + *len + 2, data, n);
    *len += 2 + n;
    return 1;
}

/* Reverse n bytes from src into dst (big-endian in, little-endian out). */
static void adv_reverse(uint8_t *dst, const uint8_t *src, size_t n) {
    for (size_t i = 0; i < n; i++) dst[i] = src[n - 1 - i];
}

size_t hv_bt_adv_build(uint8_t out[31], const uint8_t *name, size_t name_len,
                       const uint8_t *uuids16_be, size_t uuids16_len,
                       const uint8_t *uuids128_be, size_t uuids128_len,
                       const uint8_t *mfr, size_t mfr_len,
                       const int8_t *tx_power,
                       const HvBtServiceData *svc, size_t svc_count) {
    size_t len = 0;
    uint8_t flags = 0x06; /* LE General Discoverable, BR/EDR not supported */
    adv_put(out, &len, 0x01, &flags, 1);

    /* The name: shorten it to the space left rather than dropping it.
       A 26-byte name fills the packet exactly (3 flags + 2 + 26). */
    if (name && name_len) {
        size_t room = 31 - len - 2;
        if (room >= 1) {
            if (name_len <= room) adv_put(out, &len, 0x09, name, name_len);
            else adv_put(out, &len, 0x08, name, room);
        }
    }

    /* 16-bit service UUIDs: one AD 0x03 field with the whole list,
       reversed per pair; omitted whole if the list does not fit. */
    if (uuids16_be && uuids16_len >= 2) {
        size_t count = uuids16_len / 2;
        /* 13 UUIDs is the most that can ever fit (3 flags + 2 + 26). */
        if (count <= 13) {
            uint8_t le[26];
            for (size_t i = 0; i < count; i++)
                adv_reverse(le + 2 * i, uuids16_be + 2 * i, 2);
            adv_put(out, &len, 0x03, le, 2 * count);
        }
    }

    /* 128-bit service UUIDs: all fit -> 0x07 (complete); only a
       prefix fits -> 0x06 (incomplete) with what fits; none -> omit.
       At most one ever fits in a legacy packet, but count honestly. */
    if (uuids128_be && uuids128_len >= 16) {
        size_t count = uuids128_len / 16;
        size_t room = 31 - len - 2;
        size_t fits = room / 16;
        if (fits > count) fits = count;
        if (fits) {
            uint8_t le[32];
            for (size_t i = 0; i < fits; i++)
                adv_reverse(le + 16 * i, uuids128_be + 16 * i, 16);
            adv_put(out, &len, fits == count ? 0x07 : 0x06, le, 16 * fits);
        }
    }

    /* Service data: one AD field per entry, UUID reversed to
       little-endian with the payload after it (0x16 for a 16-bit
       UUID, 0x21 for 128-bit). Omitted when it does not fit, and
       skipped when the UUID is neither 2 nor 16 bytes. This is what
       the hybrid (caBLE) advertisement carries: the phone's 0xFFF9
       service data is its 20-byte encrypted payload, and without it
       the guest cannot decrypt the advertisement at all. */
    for (size_t i = 0; i < svc_count; i++) {
        const HvBtServiceData *s = &svc[i];
        if (!s->uuid_be || !s->data) continue;
        uint8_t type;
        if (s->uuid_len == 2) type = 0x16;
        else if (s->uuid_len == 16) type = 0x21;
        else continue;
        /* The largest service-data field that can ever fit. */
        uint8_t payload[2 + 16 + 255];
        size_t plen = 0;
        adv_reverse(payload, s->uuid_be, s->uuid_len);
        plen += s->uuid_len;
        size_t dlen = s->data_len;
        if (dlen > sizeof payload - plen) dlen = sizeof payload - plen;
        memcpy(payload + plen, s->data, dlen);
        plen += dlen;
        adv_put(out, &len, type, payload, plen);
    }

    /* Manufacturer data and TX power: fit-checked, skipped if full. */
    if (mfr && mfr_len) adv_put(out, &len, 0xff, mfr, mfr_len);
    if (tx_power) {
        int8_t power = *tx_power;
        adv_put(out, &len, 0x0a, &power, 1);
    }
    return len;
}
