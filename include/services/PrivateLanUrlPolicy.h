#ifndef PRIVATE_LAN_URL_POLICY_H
#define PRIVATE_LAN_URL_POLICY_H

#include <stddef.h>

// F-08 self-audit fix (2026-09-22). The original Pull-OTA LAN-only check
// (`isPrivateLanUrl()` in src/WebRoutes.cpp) tested the URL's host with
// `String::startsWith("192.168.")` etc. — a pure text-prefix test, not an IP
// parse. A DNS hostname like "192.168.attacker.example" (a syntactically
// valid name whose first label just happens to start with that text) passed
// the whitelist, even though it resolves to whatever address its owner's DNS
// server returns — completely defeating the "must be a private LAN address"
// restriction the code and the API's own error message promise.
//
// isPrivateIPv4Literal() parses `host` as EXACTLY a dotted-decimal IPv4
// literal — four numeric octets, nothing else — before checking RFC1918
// ranges. A hostname is never a match, no matter what it starts with.
inline bool isPrivateIPv4Literal(const char* host) {
    if (!host) return false;
    int octet[4];
    int idx = 0;
    int val = -1;  // -1 = no digit seen yet for the current octet
    for (const char* p = host;; p++) {
        char c = *p;
        if (c >= '0' && c <= '9') {
            if (val < 0) val = 0;
            val = val * 10 + (c - '0');
            if (val > 255) return false;
        } else if (c == '.' || c == '\0') {
            if (val < 0) return false;   // empty octet: "..", leading '.', "1..2.3"
            if (idx >= 4) return false;  // more than 4 octets
            octet[idx++] = val;
            val = -1;
            if (c == '\0') break;
        } else {
            return false;  // any non-digit, non-dot char — not a bare IPv4 literal
        }
    }
    if (idx != 4) return false;

    if (octet[0] == 192 && octet[1] == 168) return true;
    if (octet[0] == 10) return true;
    if (octet[0] == 172 && octet[1] >= 16 && octet[1] <= 31) return true;
    return false;
}

#endif
