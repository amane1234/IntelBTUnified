#pragma once

// Compact identical legacy reports within one LE Advertising Report event.
// Keep the first report and preserve order, address type, payload and RSSI.
static inline unsigned compactAdvertisingReports(uint8_t *event, unsigned n)
{
    if (n < 4 || n > 257 || event[0] != 0x3e || event[1] != n - 2 ||
        event[2] != 2 || event[3] < 2)
        return n;
    unsigned end = 4;
    for (unsigned i = 0; i < event[3]; ++i) {
        if (end + 10 > n || event[end + 8] > 31)
            return n;
        end += 10 + event[end + 8];
    }
    if (end != n)
        return n;
    unsigned src = 4, dst = 4, kept = 0;
    while (src < n) {
        unsigned length = 10 + event[src + 8];
        bool duplicate = false;
        for (unsigned i = 4; i < dst; i += 10 + event[i + 8]) {
            if (length == 10U + event[i + 8] && !memcmp(event + src, event + i, length)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            memmove(event + dst, event + src, length);
            dst += length;
            ++kept;
        }
        src += length;
    }
    event[1] = dst - 2;
    event[3] = kept;
    return dst;
}
