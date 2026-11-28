#ifndef ORIGIN_POLICY_H
#define ORIGIN_POLICY_H

#include <stddef.h>
#include <string.h>

// CSRF ochrana mutujících požadavků (POST/PUT/DELETE).
//
// Pravidlo: hlavička Origin chybí/je prázdná  -> propustit (curl, Home Assistant,
// skripty ji neposílají); Origin je přítomná   -> jeho host[:port] musí odpovídat
// hlavičce Host (bez rozlišení velikosti písmen, schéma se ignoruje). Origin
// "null" (sandboxed iframe, file://, redirect z cizího původu) se odmítá.
// Prohlížeč cizí stránce Origin vždy přidá a nelze ho z JS podvrhnout, takže
// cross-site formulář/fetch na zařízení projde jen bez Origin = nikdy z prohlížeče.
// Výchozí porty (prázdný, 80, 443) se považují za shodné — prohlížeče je z Origin
// i Host vynechávají. Čisté, bez závislosti na Arduino.h.

namespace origin_policy_detail {

struct HostPort {
    char host[96];
    char port[8];   // "" = výchozí
    bool ok;
};

inline char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

// Rozebere "host", "host:port", "[v6]" i "[v6]:port"; případné schéma a cestu odřízne.
inline HostPort parse(const char* s, bool stripScheme) {
    HostPort r; r.host[0] = 0; r.port[0] = 0; r.ok = false;
    if (!s) return r;
    while (*s == ' ' || *s == '\t') s++;
    if (stripScheme) {
        const char* sep = strstr(s, "://");
        if (sep) s = sep + 3;
    }
    size_t n = 0;
    while (s[n] && s[n] != '/' && s[n] != ' ' && s[n] != '\t') n++;   // konec authority
    if (n == 0 || n >= sizeof(r.host) - 1) return r;
    for (size_t i = 0; i < n; i++) if (s[i] == '@') return r;         // userinfo = neplatné
    size_t hostEnd = n, portStart = n;
    if (s[0] == '[') {
        size_t close = 0;
        for (size_t i = 1; i < n; i++) if (s[i] == ']') { close = i; break; }
        if (!close) return r;
        hostEnd = close + 1;
        if (hostEnd < n) {
            if (s[hostEnd] != ':') return r;
            portStart = hostEnd + 1;
        }
    } else {
        for (size_t i = 0; i < n; i++) if (s[i] == ':') { hostEnd = i; portStart = i + 1; break; }
    }
    if (hostEnd == 0) return r;
    for (size_t i = 0; i < hostEnd; i++) r.host[i] = lc(s[i]);
    r.host[hostEnd] = 0;
    if (portStart < n) {
        size_t pl = n - portStart;
        if (pl >= sizeof(r.port)) return r;
        for (size_t i = 0; i < pl; i++) {
            if (s[portStart + i] < '0' || s[portStart + i] > '9') return r;
            r.port[i] = s[portStart + i];
        }
        r.port[pl] = 0;
        if (!strcmp(r.port, "80") || !strcmp(r.port, "443")) r.port[0] = 0;
    }
    r.ok = true;
    return r;
}

}  // namespace origin_policy_detail

// true = požadavek smí pokračovat. origin/host mohou být nullptr (hlavička chybí).
inline bool originAllowed(const char* origin, const char* host) {
    if (!origin || !*origin) return true;                       // bez Origin = ne-prohlížeč
    if (!strstr(origin, "://")) return false;                   // Origin vždy nese schéma ("null" -> odmítnout)
    origin_policy_detail::HostPort o = origin_policy_detail::parse(origin, true);
    if (!o.ok) return false;
    origin_policy_detail::HostPort h = origin_policy_detail::parse(host, false);
    if (!h.ok) return false;
    return strcmp(o.host, h.host) == 0 && strcmp(o.port, h.port) == 0;
}

#endif  // ORIGIN_POLICY_H
