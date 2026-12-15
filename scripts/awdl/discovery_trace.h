// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t discovery_be16(const uint8_t *bytes)
{
    return (uint16_t)((bytes[0] << 8) | bytes[1]);
}

static uint32_t discovery_be32(const uint8_t *bytes)
{
    return ((uint32_t)discovery_be16(bytes) << 16) | discovery_be16(bytes + 2);
}

// The lab listener uses port 8771. Record TCP bookkeeping only, without
// endpoint addresses or contents. Both hooks run on the daemon event thread.
static void trace_discovery_tcp(const uint8_t *packet, int length, int outgoing)
{
    enum { ipv6_next_header_tcp = 6 };
    static int enabled = -1;
    static unsigned count;
    if (enabled < 0) {
        const char *setting = getenv("NEKODROP_DISCOVERY_TCP_TRACE");
        enabled = setting && strcmp(setting, "1") == 0;
    }
    if (!enabled || count >= 384 || length < 60 || packet[0] >> 4 != 6 || packet[6] != ipv6_next_header_tcp)
        return;
    const unsigned payload_length = discovery_be16(packet + 4);
    const uint8_t *tcp = packet + 40;
    const unsigned header_length = (tcp[12] >> 4) * 4;
    if (header_length < 20 || payload_length < header_length || payload_length > (unsigned)length - 40)
        return;
    if (discovery_be16(tcp + (outgoing ? 0 : 2)) != 8771)
        return;
    FILETIME when;
    GetSystemTimePreciseAsFileTime(&when);
    const uint64_t ticks = ((uint64_t)when.dwHighDateTime << 32) | when.dwLowDateTime;
    fprintf(stderr, "discovery_tcp utc_ms=%llu direction=%s port=%u seq=%u ack=%u flags=%02x bytes=%u\n",
            (unsigned long long)((ticks - UINT64_C(116444736000000000)) / 10000),
            outgoing ? "to_phone" : "from_phone", discovery_be16(tcp + (outgoing ? 2 : 0)),
            discovery_be32(tcp + 4), discovery_be32(tcp + 8), tcp[13], payload_length - header_length);
    ++count;
}
