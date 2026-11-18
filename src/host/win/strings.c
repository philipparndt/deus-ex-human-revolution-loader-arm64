// UTF-16 / ANSI (code page 1252) string helpers and the kernel32 string functions.
#include "win.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

// cp1252 0x80..0x9f -> Unicode (0 = undefined, mapped like Windows to the same code point)
static const uint16_t cp1252_hi[32] = {0x20ac, 0x81,   0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
                                       0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0x8d,   0x017d, 0x8f,
                                       0x90,   0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
                                       0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x9d,   0x017e, 0x0178};

static uint32_t cp1252_to_uni(uint8_t c) { return c >= 0x80 && c < 0xa0 ? cp1252_hi[c - 0x80] : c; }
static int uni_to_cp1252(uint32_t u) {
    if (u < 0x80 || (u >= 0xa0 && u < 0x100)) return (int)u;
    for (int i = 0; i < 32; i++)
        if (cp1252_hi[i] == u) return 0x80 + i;
    return '?';
}

// UTF-8 encode/decode
static int utf8_put(char *d, uint32_t u) {
    if (u < 0x80) return d[0] = (char)u, 1;
    if (u < 0x800) return d[0] = (char)(0xc0 | u >> 6), d[1] = (char)(0x80 | (u & 0x3f)), 2;
    if (u < 0x10000)
        return d[0] = (char)(0xe0 | u >> 12), d[1] = (char)(0x80 | ((u >> 6) & 0x3f)), d[2] = (char)(0x80 | (u & 0x3f)), 3;
    d[0] = (char)(0xf0 | u >> 18), d[1] = (char)(0x80 | ((u >> 12) & 0x3f)), d[2] = (char)(0x80 | ((u >> 6) & 0x3f));
    d[3] = (char)(0x80 | (u & 0x3f));
    return 4;
}
static uint32_t utf8_get(const char **ps) {
    const uint8_t *s = (const uint8_t *)*ps;
    uint32_t u = s[0];
    int n = 1;
    if (u >= 0xf0 && s[1] && s[2] && s[3]) u = (u & 7) << 18 | (s[1] & 0x3fu) << 12 | (s[2] & 0x3fu) << 6 | (s[3] & 0x3fu), n = 4;
    else if (u >= 0xe0 && s[1] && s[2]) u = (u & 15) << 12 | (s[1] & 0x3fu) << 6 | (s[2] & 0x3fu), n = 3;
    else if (u >= 0xc0 && s[1]) u = (u & 31) << 6 | (s[1] & 0x3fu), n = 2;
    *ps += n;
    return u;
}

uint32_t win_wcslen(gaddr_t ws) {
    uint32_t n = 0;
    while (gread16(ws + 2 * n)) n++;
    return n;
}

static char *wstr_n(gaddr_t ws, uint32_t n) {
    char *out = malloc(n * 3 + 1), *d = out;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t u = gread16(ws + 2 * i);
        if (u >= 0xd800 && u < 0xdc00 && i + 1 < n) {
            uint32_t lo = gread16(ws + 2 * (i + 1));
            if (lo >= 0xdc00 && lo < 0xe000) u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00), i++;
        }
        d += utf8_put(d, u);
    }
    *d = 0;
    return out;
}

char *win_wstr(gaddr_t ws) { return ws ? wstr_n(ws, win_wcslen(ws)) : NULL; }

uint32_t win_wlen_utf8(const char *s) {
    uint32_t n = 0;
    while (*s) n += utf8_get(&s) >= 0x10000 ? 2 : 1;
    return n;
}

uint32_t win_put_wstr(gaddr_t dst, uint32_t cap, const char *s) {
    if (!cap) return 0;
    uint32_t n = 0;
    while (*s) {
        uint32_t u = utf8_get(&s);
        if (u >= 0x10000) {
            if (n + 2 >= cap) break;
            u -= 0x10000;
            gwrite16(dst + 2 * n++, (uint16_t)(0xd800 + (u >> 10)));
            gwrite16(dst + 2 * n++, (uint16_t)(0xdc00 + (u & 0x3ff)));
        } else {
            if (n + 1 >= cap) break;
            gwrite16(dst + 2 * n++, (uint16_t)u);
        }
    }
    gwrite16(dst + 2 * n, 0);
    return n;
}

static char *astr_n(gaddr_t s, uint32_t n) {
    char *out = malloc(n * 3 + 1), *d = out;
    for (uint32_t i = 0; i < n; i++) d += utf8_put(d, cp1252_to_uni(gread8(s + i)));
    *d = 0;
    return out;
}

char *win_astr(gaddr_t s) { return s ? astr_n(s, (uint32_t)strlen(g2h(s))) : NULL; }

uint32_t win_put_astr(gaddr_t dst, uint32_t cap, const char *s) {
    if (!cap) return 0;
    uint32_t n = 0;
    while (*s && n + 1 < cap) gwrite8(dst + n++, (uint8_t)uni_to_cp1252(utf8_get(&s)));
    gwrite8(dst + n, 0);
    return n;
}

// --- kernel32 code page functions ---------------------------------------------------------------------
WAPI(kernel32, GetACP, 0) { RET(1252); }
WAPI(kernel32, GetOEMCP, 0) { RET(437); }
WAPI(kernel32, IsValidCodePage, 1) { RET(ARG(0) == 1252 || ARG(0) == 437 || ARG(0) == 65001 || ARG(0) == 0); }

// GetCPInfo(cp, CPINFO*): MaxCharSize, DefaultChar[2], LeadByte[12]
WAPI(kernel32, GetCPInfo, 2) {
    gaddr_t p = ARG(1);
    memset(g2h(p), 0, 20);
    gwrite32(p, ARG(0) == 65001 ? 4 : 1);
    gwrite8(p + 4, '?');
    RET(1);
}

// MultiByteToWideChar(cp, flags, src, srclen, dst, dstlen)
WAPI(kernel32, MultiByteToWideChar, 6) {
    uint32_t cp = ARG(0);
    gaddr_t src = ARG(2), dst = ARG(4);
    int32_t slen = ARGI(3), dlen = ARGI(5);
    if (!src) {
        win_set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
    }
    uint32_t n = slen < 0 ? (uint32_t)strlen(g2h(src)) + 1 : (uint32_t)slen;
    uint32_t out = 0;
    const uint8_t *s = g2h(src), *end = s + n;
    while (s < end) {
        uint32_t u;
        if (cp == 65001) {
            const char *p = (const char *)s;
            u = utf8_get(&p);
            s = (const uint8_t *)p;
        } else u = cp1252_to_uni(*s++);
        uint32_t units = u >= 0x10000 ? 2 : 1;
        if (dlen) {
            if (out + units > (uint32_t)dlen) {
                win_set_last_error(ERROR_INSUFFICIENT_BUFFER);
                RET(0);
            }
            if (units == 2) {
                gwrite16(dst + 2 * out, (uint16_t)(0xd800 + ((u - 0x10000) >> 10)));
                gwrite16(dst + 2 * out + 2, (uint16_t)(0xdc00 + ((u - 0x10000) & 0x3ff)));
            } else gwrite16(dst + 2 * out, (uint16_t)u);
        }
        out += units;
    }
    RET(out);
}

// WideCharToMultiByte(cp, flags, src, srclen, dst, dstlen, defchar, useddef)
WAPI(kernel32, WideCharToMultiByte, 8) {
    uint32_t cp = ARG(0);
    gaddr_t src = ARG(2), dst = ARG(4), used = ARG(7);
    int32_t slen = ARGI(3), dlen = ARGI(5);
    if (!src) {
        win_set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
    }
    uint32_t n = slen < 0 ? win_wcslen(src) + 1 : (uint32_t)slen;
    uint32_t out = 0;
    if (used) gwrite32(used, 0);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t u = gread16(src + 2 * i);
        char buf[4];
        int k;
        if (cp == 65001) {
            if (u >= 0xd800 && u < 0xdc00 && i + 1 < n) u = 0x10000 + ((u - 0xd800) << 10) + (gread16(src + 2 * ++i) - 0xdc00);
            k = utf8_put(buf, u);
        } else {
            int c = uni_to_cp1252(u);
            if (c == '?' && u != '?' && used) gwrite32(used, 1);
            buf[0] = (char)c, k = 1;
        }
        if (dlen) {
            if (out + (uint32_t)k > (uint32_t)dlen) {
                win_set_last_error(ERROR_INSUFFICIENT_BUFFER);
                RET(0);
            }
            memcpy((char *)g2h(dst) + out, buf, (size_t)k);
        }
        out += (uint32_t)k;
    }
    RET(out);
}

// GetStringTypeW(type, src, len, chartype[])
WAPI(kernel32, GetStringTypeW, 4) {
    gaddr_t src = ARG(1), out = ARG(3);
    int32_t n = ARGI(2);
    if (n < 0) n = (int32_t)win_wcslen(src) + 1;
    for (int32_t i = 0; i < n; i++) {
        uint32_t c = gread16(src + 2 * i);
        uint16_t t = 0;
        if (ARG(0) == 1) { // CT_CTYPE1
            if (iswupper(c)) t |= 1;
            if (iswlower(c)) t |= 2;
            if (iswdigit(c)) t |= 4;
            if (iswspace(c)) t |= 8;
            if (iswpunct(c)) t |= 0x10;
            if (iswcntrl(c)) t |= 0x20;
            if (c == ' ' || c == '\t') t |= 0x40;
            if (iswxdigit(c)) t |= 0x80;
            if (iswalpha(c)) t |= 0x100;
            if (c) t |= 0x200; // C1_DEFINED
        }
        gwrite16(out + 2 * (uint32_t)i, t);
    }
    RET(1);
}

// GetStringTypeA(lcid, type, src, len, chartype[])
WAPI(kernel32, GetStringTypeA, 5) {
    gaddr_t src = ARG(2), out = ARG(4);
    int32_t n = ARGI(3);
    if (n < 0) n = (int32_t)strlen(g2h(src)) + 1;
    for (int32_t i = 0; i < n; i++) {
        uint32_t c = cp1252_to_uni(gread8(src + (uint32_t)i));
        uint16_t t = 0;
        if (ARG(1) == 1) {
            if (iswupper(c)) t |= 1;
            if (iswlower(c)) t |= 2;
            if (iswdigit(c)) t |= 4;
            if (iswspace(c)) t |= 8;
            if (iswpunct(c)) t |= 0x10;
            if (iswcntrl(c)) t |= 0x20;
            if (c == ' ' || c == '\t') t |= 0x40;
            if (iswxdigit(c)) t |= 0x80;
            if (iswalpha(c)) t |= 0x100;
            if (c) t |= 0x200;
        }
        gwrite16(out + 2 * (uint32_t)i, t);
    }
    RET(1);
}

// LCMapStringW(lcid, flags, src, srclen, dst, dstlen): case mapping only
WAPI(kernel32, LCMapStringW, 6) {
    uint32_t flags = ARG(1);
    gaddr_t src = ARG(2), dst = ARG(4);
    int32_t n = ARGI(3), dlen = ARGI(5);
    if (n < 0) n = (int32_t)win_wcslen(src) + 1;
    if (!dlen) RET(n);
    if (dlen < n) {
        win_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
    }
    for (int32_t i = 0; i < n; i++) {
        uint32_t c = gread16(src + 2 * (uint32_t)i);
        if (flags & 0x100) c = towupper(c);      // LCMAP_UPPERCASE
        else if (flags & 0x200) c = towlower(c); // LCMAP_LOWERCASE
        gwrite16(dst + 2 * (uint32_t)i, (uint16_t)c);
    }
    RET(n);
}

WAPI(kernel32, LCMapStringA, 6) {
    uint32_t flags = ARG(1);
    gaddr_t src = ARG(2), dst = ARG(4);
    int32_t n = ARGI(3), dlen = ARGI(5);
    if (n < 0) n = (int32_t)strlen(g2h(src)) + 1;
    if (!dlen) RET(n);
    if (dlen < n) {
        win_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
    }
    for (int32_t i = 0; i < n; i++) {
        uint32_t c = cp1252_to_uni(gread8(src + (uint32_t)i));
        if (flags & 0x100) c = towupper(c);
        else if (flags & 0x200) c = towlower(c);
        gwrite8(dst + (uint32_t)i, (uint8_t)uni_to_cp1252(c));
    }
    RET(n);
}

static int cmp_units(uint32_t a, uint32_t b, uint32_t flags) {
    if (flags & 1) a = towlower(a), b = towlower(b); // NORM_IGNORECASE
    return a < b ? -1 : a > b;
}

// CompareStringW(lcid, flags, s1, n1, s2, n2) -> 1 (<), 2 (=), 3 (>)
WAPI(kernel32, CompareStringW, 6) {
    gaddr_t a = ARG(2), b = ARG(4);
    int32_t na = ARGI(3), nb = ARGI(5);
    if (na < 0) na = (int32_t)win_wcslen(a);
    if (nb < 0) nb = (int32_t)win_wcslen(b);
    for (int32_t i = 0; i < na && i < nb; i++) {
        int c = cmp_units(gread16(a + 2 * (uint32_t)i), gread16(b + 2 * (uint32_t)i), ARG(1));
        if (c) RET(c < 0 ? 1 : 3);
    }
    RET(na < nb ? 1 : na > nb ? 3 : 2);
}

WAPI(kernel32, CompareStringA, 6) {
    gaddr_t a = ARG(2), b = ARG(4);
    int32_t na = ARGI(3), nb = ARGI(5);
    if (na < 0) na = (int32_t)strlen(g2h(a));
    if (nb < 0) nb = (int32_t)strlen(g2h(b));
    for (int32_t i = 0; i < na && i < nb; i++) {
        int c = cmp_units(cp1252_to_uni(gread8(a + (uint32_t)i)), cp1252_to_uni(gread8(b + (uint32_t)i)), ARG(1));
        if (c) RET(c < 0 ? 1 : 3);
    }
    RET(na < nb ? 1 : na > nb ? 3 : 2);
}

// --- locale ------------------------------------------------------------------------------------------
WAPI(kernel32, GetUserDefaultLCID, 0) { RET(0x409); }
WAPI(kernel32, GetSystemDefaultLangID, 0) { RET(0x409); }
WAPI(kernel32, IsValidLocale, 2) { RET(1); }
WAPI(kernel32, EnumSystemLocalesA, 2) { RET(1); }

static const char *locale_info(uint32_t type) {
    switch (type & 0xffff) {
    case 0x1: return "0409";            // LOCALE_ILANGUAGE
    case 0x3: return "ENU";             // LOCALE_SABBREVLANGNAME
    case 0x7: return "USA";             // LOCALE_SABBREVCTRYNAME
    case 0xb: return "437";             // LOCALE_IDEFAULTCODEPAGE
    case 0x1004: return "1252";         // LOCALE_IDEFAULTANSICODEPAGE
    case 0x5: return "1";               // LOCALE_ICOUNTRY
    case 0xe: return ".";               // LOCALE_SDECIMAL
    case 0xf: return ",";               // LOCALE_STHOUSAND
    case 0x1001: return "English";      // LOCALE_SENGLANGUAGE
    case 0x1002: return "United States"; // LOCALE_SENGCOUNTRY
    case 0x59: return "en";             // LOCALE_SISO639LANGNAME
    case 0x5a: return "US";             // LOCALE_SISO3166CTRYNAME
    default: return "";
    }
}

WAPI(kernel32, GetLocaleInfoW, 4) {
    const char *s = locale_info(ARG(1));
    uint32_t need = win_wlen_utf8(s) + 1;
    if (!ARG(3)) RET(need);
    if (ARG(3) < need) {
        win_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
    }
    win_put_wstr(ARG(2), ARG(3), s);
    RET(need);
}

WAPI(kernel32, GetLocaleInfoA, 4) {
    const char *s = locale_info(ARG(1));
    uint32_t need = (uint32_t)strlen(s) + 1;
    if (!ARG(3)) RET(need);
    if (ARG(3) < need) {
        win_set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
    }
    win_put_astr(ARG(2), ARG(3), s);
    RET(need);
}

WAPI(kernel32, MulDiv, 3) {
    int32_t a = ARGI(0), b = ARGI(1), c = ARGI(2);
    if (!c) RET(-1);
    int64_t v = (int64_t)a * b;
    // rounds half away from zero like Windows
    int64_t q = (v + ((v < 0) != (c < 0) ? -(int64_t)labs(c) / 2 : (int64_t)labs(c) / 2)) / c;
    RET((int32_t)q);
}
