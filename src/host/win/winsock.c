// Winsock 2 (ws2_32.dll, mostly imported by ordinal) on BSD sockets.
//
// SOCKET values are host file descriptors. Windows' sockaddr has no sin_len
// byte and AF_INET6 is 23, fd_set is a count plus an array of sockets; both
// are converted. Errors are reported as WSA codes (10000 + Windows' errno).
#include "win.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define INVALID_SOCKET 0xffffffffu
#define SOCKET_ERROR 0xffffffffu
#define WAF_INET6 23

static _Thread_local uint32_t wsa_error;

static uint32_t wsa_code(int e) {
    switch (e) {
    case EINTR: return 10004;
    case EBADF: return 10009;
    case EACCES: return 10013;
    case EFAULT: return 10014;
    case EINVAL: return 10022;
    case EMFILE: return 10024;
    case EWOULDBLOCK: return 10035;
    case EINPROGRESS: return 10036;
    case EALREADY: return 10037;
    case ENOTSOCK: return 10038;
    case EDESTADDRREQ: return 10039;
    case EMSGSIZE: return 10040;
    case EPROTOTYPE: return 10041;
    case ENOPROTOOPT: return 10042;
    case EPROTONOSUPPORT: return 10043;
    case EOPNOTSUPP: return 10045;
    case EAFNOSUPPORT: return 10047;
    case EADDRINUSE: return 10048;
    case EADDRNOTAVAIL: return 10049;
    case ENETDOWN: return 10050;
    case ENETUNREACH: return 10051;
    case ECONNABORTED: return 10053;
    case ECONNRESET: return 10054;
    case ENOBUFS: return 10055;
    case EISCONN: return 10056;
    case ENOTCONN: return 10057;
    case ETIMEDOUT: return 10060;
    case ECONNREFUSED: return 10061;
    case EHOSTUNREACH: return 10065;
    default: return 10022;
    }
}
static uint32_t fail(void) {
    wsa_error = wsa_code(errno);
    win_set_last_error(wsa_error);
    return SOCKET_ERROR;
}

// guest sockaddr -> host sockaddr; returns the host length (0 if unsupported)
static socklen_t sa_in(gaddr_t g, uint32_t glen, struct sockaddr_storage *h) {
    memset(h, 0, sizeof *h);
    if (!g || glen < 2) return 0;
    uint16_t fam = gread16(g);
    if (fam == AF_INET && glen >= 16) {
        struct sockaddr_in *s = (struct sockaddr_in *)h;
        s->sin_len = sizeof *s;
        s->sin_family = AF_INET;
        memcpy(&s->sin_port, g2h(g + 2), 2);
        memcpy(&s->sin_addr, g2h(g + 4), 4);
        return sizeof *s;
    }
    if (fam == WAF_INET6 && glen >= 28) {
        struct sockaddr_in6 *s = (struct sockaddr_in6 *)h;
        s->sin6_len = sizeof *s;
        s->sin6_family = AF_INET6;
        memcpy(&s->sin6_port, g2h(g + 2), 2);
        memcpy(&s->sin6_flowinfo, g2h(g + 4), 4);
        memcpy(&s->sin6_addr, g2h(g + 8), 16);
        memcpy(&s->sin6_scope_id, g2h(g + 24), 4);
        return sizeof *s;
    }
    return 0;
}
// host sockaddr -> guest buffer with *plen capacity (updated)
static void sa_out(const struct sockaddr_storage *h, gaddr_t g, gaddr_t plen) {
    if (!g || !plen) return;
    uint32_t cap = gread32(plen);
    uint8_t buf[28] = {0};
    uint32_t n = 0;
    if (h->ss_family == AF_INET) {
        const struct sockaddr_in *s = (const void *)h;
        buf[0] = AF_INET;
        memcpy(buf + 2, &s->sin_port, 2);
        memcpy(buf + 4, &s->sin_addr, 4);
        n = 16;
    } else if (h->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s = (const void *)h;
        buf[0] = WAF_INET6;
        memcpy(buf + 2, &s->sin6_port, 2);
        memcpy(buf + 4, &s->sin6_flowinfo, 4);
        memcpy(buf + 8, &s->sin6_addr, 16);
        memcpy(buf + 24, &s->sin6_scope_id, 4);
        n = 28;
    }
    memcpy(g2h(g), buf, n < cap ? n : cap);
    gwrite32(plen, n);
}

static int host_family(uint32_t f) { return f == WAF_INET6 ? AF_INET6 : (int)f; }

static uint32_t new_socket(uint32_t af, uint32_t type, uint32_t proto) {
    int fd = socket(host_family(af), (int)type, (int)proto);
    if (fd < 0) return fail();
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    return (uint32_t)fd;
}

// socket (#23)
THUNK_AS(w_ws2_23, "ws2_32.dll!#23") {
    r->pop = 12;
    RET(new_socket(ARG(0), ARG(1), ARG(2)));
}
// WSASocketW(af, type, proto, info, group, flags)
WAPI(ws2_32, WSASocketW, 6) { RET(new_socket(ARG(0), ARG(1), ARG(2))); }
WAPI(ws2_32, WSASocketA, 6) { RET(new_socket(ARG(0), ARG(1), ARG(2))); }

// closesocket (#3)
THUNK_AS(w_ws2_3, "ws2_32.dll!#3") {
    r->pop = 4;
    RET(close((int)ARG(0)) ? fail() : 0);
}
// bind (#2), connect (#4)
THUNK_AS(w_ws2_2, "ws2_32.dll!#2") {
    r->pop = 12;
    struct sockaddr_storage h;
    socklen_t l = sa_in(ARG(1), ARG(2), &h);
    RET(bind((int)ARG(0), (struct sockaddr *)&h, l) ? fail() : 0);
}
THUNK_AS(w_ws2_4, "ws2_32.dll!#4") {
    r->pop = 12;
    struct sockaddr_storage h;
    socklen_t l = sa_in(ARG(1), ARG(2), &h);
    RET(connect((int)ARG(0), (struct sockaddr *)&h, l) ? fail() : 0);
}
// accept (#1)
THUNK_AS(w_ws2_1, "ws2_32.dll!#1") {
    r->pop = 12;
    struct sockaddr_storage h;
    socklen_t l = sizeof h;
    int fd = accept((int)ARG(0), (struct sockaddr *)&h, &l);
    if (fd < 0) RET(fail());
    sa_out(&h, ARG(1), ARG(2));
    RET(fd);
}
// listen (#13), shutdown (#22)
THUNK_AS(w_ws2_13, "ws2_32.dll!#13") {
    r->pop = 8;
    RET(listen((int)ARG(0), (int)ARG(1)) ? fail() : 0);
}
THUNK_AS(w_ws2_22, "ws2_32.dll!#22") {
    r->pop = 8;
    RET(shutdown((int)ARG(0), (int)ARG(1)) ? fail() : 0);
}
// getpeername (#5), getsockname (#6)
THUNK_AS(w_ws2_5, "ws2_32.dll!#5") {
    r->pop = 12;
    struct sockaddr_storage h;
    socklen_t l = sizeof h;
    if (getpeername((int)ARG(0), (struct sockaddr *)&h, &l)) RET(fail());
    sa_out(&h, ARG(1), ARG(2));
    RET(0);
}
THUNK_AS(w_ws2_6, "ws2_32.dll!#6") {
    r->pop = 12;
    struct sockaddr_storage h;
    socklen_t l = sizeof h;
    if (getsockname((int)ARG(0), (struct sockaddr *)&h, &l)) RET(fail());
    sa_out(&h, ARG(1), ARG(2));
    RET(0);
}
// getsockopt (#7) / setsockopt (#21)(s, level, name, val, len): the common
// option numbers are the same on both systems
static int opt_name(uint32_t level, uint32_t name) {
    if (level == 0xffff && name == 0xfffffffb) return SO_REUSEADDR; // SO_EXCLUSIVEADDRUSE (~SO_REUSEADDR)
    return (int)name;
}
THUNK_AS(w_ws2_7, "ws2_32.dll!#7") {
    r->pop = 20;
    socklen_t l = ARG(4) ? gread32(ARG(4)) : 0;
    uint8_t buf[64];
    if (l > sizeof buf) l = sizeof buf;
    if (getsockopt((int)ARG(0), (int)ARG(1), opt_name(ARG(1), ARG(2)), buf, &l)) RET(fail());
    memcpy(g2h(ARG(3)), buf, l);
    gwrite32(ARG(4), l);
    RET(0);
}
THUNK_AS(w_ws2_21, "ws2_32.dll!#21") {
    r->pop = 20;
    if (ARG(1) == 0xffff && ARG(2) == 0xfffffffb) RET(0); // SO_EXCLUSIVEADDRUSE: default here
    if (setsockopt((int)ARG(0), (int)ARG(1), opt_name(ARG(1), ARG(2)), g2h(ARG(3)), ARG(4))) {
        LOGD("win: setsockopt(%u, %#x, %#x) failed", ARG(0), ARG(1), ARG(2));
        RET(fail());
    }
    RET(0);
}
// ioctlsocket (#10)(s, cmd, *arg)
THUNK_AS(w_ws2_10, "ws2_32.dll!#10") {
    r->pop = 12;
    uint32_t cmd = ARG(1);
    if (cmd == 0x8004667e) { // FIONBIO
        int fl = fcntl((int)ARG(0), F_GETFL);
        fl = gread32(ARG(2)) ? fl | O_NONBLOCK : fl & ~O_NONBLOCK;
        RET(fcntl((int)ARG(0), F_SETFL, fl) ? fail() : 0);
    }
    if (cmd == 0x4004667f) { // FIONREAD
        int n = 0;
        if (ioctl((int)ARG(0), FIONREAD, &n)) RET(fail());
        gwrite32(ARG(2), (uint32_t)n);
        RET(0);
    }
    wsa_error = 10045;
    RET(SOCKET_ERROR);
}
// recv (#16), recvfrom (#17), send (#19), sendto (#20)
static int msg_flags(uint32_t f) { return (f & 1 ? MSG_OOB : 0) | (f & 2 ? MSG_PEEK : 0); }
THUNK_AS(w_ws2_16, "ws2_32.dll!#16") {
    r->pop = 16;
    ssize_t n = recv((int)ARG(0), g2h(ARG(1)), ARG(2), msg_flags(ARG(3)));
    RET(n < 0 ? fail() : (uint32_t)n);
}
THUNK_AS(w_ws2_17, "ws2_32.dll!#17") {
    r->pop = 24;
    struct sockaddr_storage h;
    socklen_t l = sizeof h;
    ssize_t n = recvfrom((int)ARG(0), g2h(ARG(1)), ARG(2), msg_flags(ARG(3)), (struct sockaddr *)&h, &l);
    if (n < 0) RET(fail());
    sa_out(&h, ARG(4), ARG(5));
    RET((uint32_t)n);
}
THUNK_AS(w_ws2_19, "ws2_32.dll!#19") {
    r->pop = 16;
    ssize_t n = send((int)ARG(0), g2h(ARG(1)), ARG(2), msg_flags(ARG(3)));
    RET(n < 0 ? fail() : (uint32_t)n);
}
THUNK_AS(w_ws2_20, "ws2_32.dll!#20") {
    r->pop = 24;
    struct sockaddr_storage h;
    socklen_t l = sa_in(ARG(4), ARG(5), &h);
    ssize_t n = sendto((int)ARG(0), g2h(ARG(1)), ARG(2), msg_flags(ARG(3)), l ? (struct sockaddr *)&h : NULL, l);
    RET(n < 0 ? fail() : (uint32_t)n);
}

// select (#18)(nfds, read, write, except, timeout): Windows fd_set = u32 count, SOCKET[64]
static int fds_to_poll(gaddr_t set, short ev, struct pollfd *p, int n) {
    if (!set) return n;
    uint32_t c = gread32(set);
    for (uint32_t i = 0; i < c && n < 192; i++) {
        int fd = (int)gread32(set + 4 + 4 * i);
        int k = 0;
        while (k < n && p[k].fd != fd) k++;
        if (k == n) p[n].fd = fd, p[n].events = 0, p[n].revents = 0, n++;
        p[k].events |= ev;
    }
    return n;
}
static uint32_t poll_to_fds(gaddr_t set, short ev, const struct pollfd *p, int n) {
    if (!set) return 0;
    uint32_t c = gread32(set), out = 0;
    for (uint32_t i = 0; i < c; i++) {
        int fd = (int)gread32(set + 4 + 4 * i);
        for (int k = 0; k < n; k++)
            if (p[k].fd == fd && (p[k].revents & (ev | POLLHUP | POLLERR | POLLNVAL))) {
                gwrite32(set + 4 + 4 * out++, (uint32_t)fd);
                break;
            }
    }
    gwrite32(set, out);
    return out;
}
THUNK_AS(w_ws2_18, "ws2_32.dll!#18") {
    r->pop = 20;
    struct pollfd p[192];
    int n = 0;
    n = fds_to_poll(ARG(1), POLLIN, p, n);
    n = fds_to_poll(ARG(2), POLLOUT, p, n);
    n = fds_to_poll(ARG(3), POLLPRI, p, n);
    int ms = -1;
    if (ARG(4)) ms = (int)(gread32(ARG(4)) * 1000 + gread32(ARG(4) + 4) / 1000);
    int rc = poll(p, (nfds_t)n, ms);
    if (rc < 0) RET(fail());
    uint32_t total = poll_to_fds(ARG(1), POLLIN, p, n) + poll_to_fds(ARG(2), POLLOUT, p, n) + poll_to_fds(ARG(3), POLLPRI, p, n);
    RET(total);
}
// __WSAFDIsSet (#151)(s, set)
THUNK_AS(w_ws2_151, "ws2_32.dll!#151") {
    r->pop = 8;
    gaddr_t set = ARG(1);
    uint32_t c = gread32(set);
    for (uint32_t i = 0; i < c; i++)
        if (gread32(set + 4 + 4 * i) == ARG(0)) RET(1);
    RET(0);
}

// byte order: htonl (#8), htons (#9), ntohl (#14), ntohs (#15)
THUNK_AS(w_ws2_8, "ws2_32.dll!#8") {
    r->pop = 4;
    RET(htonl(ARG(0)));
}
THUNK_AS(w_ws2_9, "ws2_32.dll!#9") {
    r->pop = 4;
    RET(htons((uint16_t)ARG(0)));
}
THUNK_AS(w_ws2_14, "ws2_32.dll!#14") {
    r->pop = 4;
    RET(ntohl(ARG(0)));
}
THUNK_AS(w_ws2_15, "ws2_32.dll!#15") {
    r->pop = 4;
    RET(ntohs((uint16_t)ARG(0)));
}
// inet_addr (#11), inet_ntoa (#12)
THUNK_AS(w_ws2_11, "ws2_32.dll!#11") {
    r->pop = 4;
    RET(inet_addr(ARGS(0)));
}
THUNK_AS(w_ws2_12, "ws2_32.dll!#12") {
    r->pop = 4;
    static _Thread_local gaddr_t buf;
    if (!buf) buf = gheap_alloc(16);
    struct in_addr a = {.s_addr = ARG(0)};
    win_put_astr(buf, 16, inet_ntoa(a));
    RET(buf);
}

// hostent in guest memory: {name, aliases, short type, short len, addr_list}
static gaddr_t make_hostent(const struct hostent *h) {
    static _Thread_local gaddr_t he;
    if (!h) return 0;
    if (!he) he = gheap_alloc(1024);
    int na = 0;
    while (h->h_addr_list[na] && na < 16) na++;
    gaddr_t p = he + 16, addrs = p;
    p += 4 * (uint32_t)(na + 1);
    gaddr_t aliases = p;
    gwrite32(p, 0);
    p += 4;
    for (int i = 0; i < na; i++) {
        gwrite32(addrs + 4 * (uint32_t)i, p);
        memcpy(g2h(p), h->h_addr_list[i], (size_t)h->h_length);
        p += 16;
    }
    gwrite32(addrs + 4 * (uint32_t)na, 0);
    gwrite32(he, p);
    win_put_astr(p, 256, h->h_name ? h->h_name : "");
    gwrite32(he + 4, aliases);
    gwrite16(he + 8, h->h_addrtype == AF_INET6 ? WAF_INET6 : (uint16_t)h->h_addrtype);
    gwrite16(he + 10, (uint16_t)h->h_length);
    gwrite32(he + 12, addrs);
    return he;
}
static pthread_mutex_t netdb_lock = PTHREAD_MUTEX_INITIALIZER;
// gethostbyaddr (#51)(addr, len, type), gethostbyname (#52)
THUNK_AS(w_ws2_51, "ws2_32.dll!#51") {
    r->pop = 12;
    pthread_mutex_lock(&netdb_lock);
    gaddr_t he = make_hostent(gethostbyaddr(ARGP(0), (socklen_t)ARG(1), host_family(ARG(2))));
    pthread_mutex_unlock(&netdb_lock);
    if (!he) wsa_error = 11001;
    RET(he);
}
THUNK_AS(w_ws2_52, "ws2_32.dll!#52") {
    r->pop = 4;
    pthread_mutex_lock(&netdb_lock);
    gaddr_t he = make_hostent(gethostbyname(ARGS(0)));
    pthread_mutex_unlock(&netdb_lock);
    LOGI("win: gethostbyname(%s)%s", ARGS(0), he ? "" : ": not found");
    if (!he) wsa_error = 11001; // WSAHOST_NOT_FOUND
    RET(he);
}
// getservbyport (#56)(port, proto), getservbyname (#55)(name, proto), getprotobynumber (#53)? -> none
THUNK_AS(w_ws2_53, "ws2_32.dll!#53") {
    r->pop = 4;
    RET(0);
}
THUNK_AS(w_ws2_55, "ws2_32.dll!#55") {
    r->pop = 8;
    RET(0);
}
THUNK_AS(w_ws2_56, "ws2_32.dll!#56") {
    r->pop = 8;
    RET(0);
}
// gethostname (#57)
THUNK_AS(w_ws2_57, "ws2_32.dll!#57") {
    r->pop = 8;
    win_put_astr(ARG(0), ARG(1), "localhost");
    RET(0);
}

// WSAGetLastError (#111), WSASetLastError (#112), WSAStartup (#115), WSACleanup (#116)
THUNK_AS(w_ws2_111, "ws2_32.dll!#111") { RET(wsa_error); }
THUNK_AS(w_ws2_112, "ws2_32.dll!#112") {
    r->pop = 4;
    wsa_error = ARG(0);
}
// WSADATA: wVersion, wHighVersion, szDescription[257], szSystemStatus[129], iMaxSockets, iMaxUdpDg, lpVendorInfo
THUNK_AS(w_ws2_115, "ws2_32.dll!#115") {
    r->pop = 8;
    gaddr_t d = ARG(1);
    if (d) {
        memset(g2h(d), 0, 400);
        gwrite16(d, 0x0202);
        gwrite16(d + 2, 0x0202);
        win_put_astr(d + 4, 257, "WinSock 2.0");
        win_put_astr(d + 261, 129, "Running");
    }
    RET(0);
}
THUNK_AS(w_ws2_116, "ws2_32.dll!#116") { RET(0); }
// WSACancelBlockingCall (#113) etc. not imported; #103 / #108 = WSAAsyncGetHostByName / WSACancelAsyncRequest
THUNK_AS(w_ws2_103, "ws2_32.dll!#103") {
    r->pop = 20;
    wsa_error = 10045;
    RET(0);
}
THUNK_AS(w_ws2_108, "ws2_32.dll!#108") {
    r->pop = 4;
    RET(SOCKET_ERROR);
}

// getaddrinfo(node, service, hints, *result): addrinfo = flags, family, socktype,
// protocol, addrlen, canonname, addr, next (32 bytes)
WAPI(ws2_32, getaddrinfo, 4) {
    struct addrinfo hints = {0}, *res = NULL;
    if (ARG(2)) {
        hints.ai_flags = (int)gread32(ARG(2)) & (AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST);
        hints.ai_family = host_family(gread32(ARG(2) + 4));
        hints.ai_socktype = (int)gread32(ARG(2) + 8);
        hints.ai_protocol = (int)gread32(ARG(2) + 12);
    }
    int rc = getaddrinfo(ARG(0) ? ARGS(0) : NULL, ARG(1) ? ARGS(1) : NULL, &hints, &res);
    LOGI("win: getaddrinfo(%s, %s)%s", ARG(0) ? ARGS(0) : "-", ARG(1) ? ARGS(1) : "-", rc ? ": not found" : "");
    if (rc) RET(11001);
    gaddr_t first = 0, prev = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        if (a->ai_family != AF_INET && a->ai_family != AF_INET6) continue;
        gaddr_t g = gheap_calloc(1, 32 + 28);
        gwrite32(g, 0);
        gwrite32(g + 4, a->ai_family == AF_INET6 ? WAF_INET6 : AF_INET);
        gwrite32(g + 8, (uint32_t)a->ai_socktype);
        gwrite32(g + 12, (uint32_t)a->ai_protocol);
        gaddr_t sa = g + 32, lp = gheap_alloc(4);
        gwrite32(lp, 28);
        sa_out((const struct sockaddr_storage *)a->ai_addr, sa, lp);
        gwrite32(g + 16, gread32(lp));
        gheap_free(lp);
        gwrite32(g + 20, a->ai_canonname ? gheap_strdup(a->ai_canonname) : 0);
        gwrite32(g + 24, sa);
        if (prev) gwrite32(prev + 28, g);
        else first = g;
        prev = g;
    }
    freeaddrinfo(res);
    gwrite32(ARG(3), first);
    RET(first ? 0 : 11001);
}
WAPI(ws2_32, freeaddrinfo, 1) {
    for (gaddr_t a = ARG(0); a;) {
        gaddr_t next = gread32(a + 28);
        if (gread32(a + 20)) gheap_free(gread32(a + 20));
        gheap_free(a);
        a = next;
    }
}

// WSAIoctl / WSARecv / WSASend: overlapped I/O is not supported
WAPI(ws2_32, WSAIoctl, 9) {
    wsa_error = 10045;
    RET(SOCKET_ERROR);
}
// WSARecv(s, WSABUF*, count, *received, *flags, overlapped, completion)
WAPI(ws2_32, WSARecv, 7) {
    if (ARG(5) || ARG(2) != 1) {
        wsa_error = 10045;
        RET(SOCKET_ERROR);
    }
    ssize_t n = recv((int)ARG(0), g2h(gread32(ARG(1) + 4)), gread32(ARG(1)), 0);
    if (n < 0) RET(fail());
    if (ARG(3)) gwrite32(ARG(3), (uint32_t)n);
    RET(0);
}
WAPI(ws2_32, WSASend, 7) {
    if (ARG(5) || ARG(2) != 1) {
        wsa_error = 10045;
        RET(SOCKET_ERROR);
    }
    ssize_t n = send((int)ARG(0), g2h(gread32(ARG(1) + 4)), gread32(ARG(1)), 0);
    if (n < 0) RET(fail());
    if (ARG(3)) gwrite32(ARG(3), (uint32_t)n);
    RET(0);
}
WAPI(mswsock, TransmitFile, 7) {
    wsa_error = 10045;
    RET(0);
}
