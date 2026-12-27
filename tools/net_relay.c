/* Zero-dependency standalone WebSocket <-> TCP/UDP relay for rvemu virtio-net.
 *
 * Matches web/net.js createSimpleWsTransport binary framing:
 *   0x01 TCP_OPEN      [id:u32LE, port:u16LE, ip:4B]              (client -> relay)
 *   0x02 TCP_CONNECTED [id:u32LE]                                (relay -> client)
 *   0x03 TCP_DATA      [id:u32LE, payload...]                    (bidirectional)
 *   0x04 TCP_CLOSE     [id:u32LE, err:u8]                        (bidirectional)
 *   0x05 UDP_DATA      [id:u32LE, port:u16LE, ip:4B, payload...] (bidirectional)
 *
 * Build:
 *   Windows (clang/LLVM): clang -std=c11 -Os -Wall -Wextra tools/net_relay.c -lws2_32 -o build/rvemu-net-relay.exe
 *   Linux/macOS:          cc -std=c11 -Os -Wall -Wextra tools/net_relay.c -o build/rvemu-net-relay
 *
 * Usage:
 *   rvemu-net-relay [--host 127.0.0.1] [--port 8787] [--dns 223.5.5.5]
 */

#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#define FD_SETSIZE 256
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
typedef int socklen_t;
#define INVALID_SOCK INVALID_SOCKET
#define close_sock(s) closesocket(s)
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef int sock_t;
#define INVALID_SOCK (-1)
#define close_sock(s) close(s)
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MSG_TCP_OPEN      0x01u
#define MSG_TCP_CONNECTED 0x02u
#define MSG_TCP_DATA      0x03u
#define MSG_TCP_CLOSE     0x04u
#define MSG_UDP_DATA      0x05u

#define MAX_CLIENTS       8
#define MAX_TCP_PER_CLI   64
#define MAX_UDP_PER_CLI   32
#define UDP_IDLE_SEC      10
#define MAX_WS_PAYLOAD    (1024u * 1024u)

static const char *WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
static uint8_t g_dns_ip[4] = { 223, 5, 5, 5 };
static uint8_t g_virt_dns_ip[4] = { 10, 0, 2, 3 };

/* --- Socket helpers --- */
static bool sock_would_block(void) {
#ifdef _WIN32
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEALREADY;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS;
#endif
}

static void set_nonblocking(sock_t s) {
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(s, FIONBIO, &mode);
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags >= 0) fcntl(s, F_SETFL, flags | O_NONBLOCK);
#endif
}

static void set_nodelay(sock_t s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
}

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint32_t rotl32(uint32_t v, int n) {
    return (v << n) | (v >> (32 - n));
}

/* --- Minimal SHA-1 (RFC 3174) for WebSocket handshake --- */
static void sha1_transform(uint32_t h[5], const uint8_t blk[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 80; ++i) {
        w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
        uint32_t t = rotl32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rotl32(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

static void sha1_digest(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
    uint8_t blk[64];
    size_t pos = 0;
    while (len - pos >= 64) {
        sha1_transform(h, data + pos);
        pos += 64;
    }
    size_t rem = len - pos;
    memset(blk, 0, sizeof(blk));
    if (rem > 0) memcpy(blk, data + pos, rem);
    blk[rem] = 0x80u;
    if (rem > 55) {
        sha1_transform(h, blk);
        memset(blk, 0, sizeof(blk));
    }
    uint64_t bits = (uint64_t)len * 8ull;
    for (int i = 0; i < 8; ++i) {
        blk[63 - i] = (uint8_t)((bits >> (i * 8)) & 0xFFu);
    }
    sha1_transform(h, blk);
    for (int i = 0; i < 5; ++i) {
        out[i * 4 + 0] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(h[i]);
    }
}

/* --- Minimal Base64 encoder --- */
static void base64_encode(const uint8_t *in, size_t len, char *out) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t j = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < len) v |= (uint32_t)in[i + 2];
        out[j++] = tbl[(v >> 18) & 63];
        out[j++] = tbl[(v >> 12) & 63];
        out[j++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out[j++] = (i + 2 < len) ? tbl[v & 63] : '=';
    }
    out[j] = '\0';
}

/* --- Growable byte buffer --- */
typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} bytebuf_t;

static void buf_free(bytebuf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static bool buf_append(bytebuf_t *b, const uint8_t *src, size_t n) {
    if (n == 0) return true;
    if (b->len + n > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 4096;
        while (ncap < b->len + n) ncap *= 2;
        uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
        if (!nd) return false;
        b->data = nd;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

static void buf_consume(bytebuf_t *b, size_t n) {
    if (n >= b->len) {
        b->len = 0;
    } else if (n > 0) {
        memmove(b->data, b->data + n, b->len - n);
        b->len -= n;
    }
}

/* --- Relay client state --- */
typedef struct {
    bool active;
    bool connecting;
    bool connected;
    uint32_t id;
    sock_t sock;
    bytebuf_t tx;
} tcp_conn_t;

typedef struct {
    bool active;
    uint32_t id;
    sock_t sock;
    time_t expire_at;
} udp_entry_t;

typedef struct {
    bool active;
    bool ws_ready;
    bool closing;
    sock_t sock;
    bytebuf_t rx;
    bytebuf_t tx;
    bytebuf_t frag;
    uint8_t frag_opcode;
    tcp_conn_t tcp[MAX_TCP_PER_CLI];
    udp_entry_t udp[MAX_UDP_PER_CLI];
} ws_client_t;

static ws_client_t g_clients[MAX_CLIENTS];

static void close_tcp(tcp_conn_t *t) {
    if (!t->active) return;
    if (t->sock != INVALID_SOCK) close_sock(t->sock);
    buf_free(&t->tx);
    memset(t, 0, sizeof(*t));
    t->sock = INVALID_SOCK;
}

static void close_udp(udp_entry_t *u) {
    if (!u->active) return;
    if (u->sock != INVALID_SOCK) close_sock(u->sock);
    memset(u, 0, sizeof(*u));
    u->sock = INVALID_SOCK;
}

static void close_client(ws_client_t *c) {
    if (!c->active) return;
    for (int i = 0; i < MAX_TCP_PER_CLI; ++i) close_tcp(&c->tcp[i]);
    for (int i = 0; i < MAX_UDP_PER_CLI; ++i) close_udp(&c->udp[i]);
    if (c->sock != INVALID_SOCK) close_sock(c->sock);
    buf_free(&c->rx);
    buf_free(&c->tx);
    buf_free(&c->frag);
    memset(c, 0, sizeof(*c));
    c->sock = INVALID_SOCK;
}

static bool ws_queue_frame(ws_client_t *c, uint8_t opcode, const uint8_t *payload, size_t len) {
    if (!c->active || c->closing) return false;
    uint8_t hdr[10];
    size_t hlen = 0;
    hdr[0] = (uint8_t)(0x80u | (opcode & 0x0Fu));
    if (len < 126) {
        hdr[1] = (uint8_t)len;
        hlen = 2;
    } else if (len < 65536) {
        hdr[1] = 126;
        hdr[2] = (uint8_t)((len >> 8) & 0xFFu);
        hdr[3] = (uint8_t)(len & 0xFFu);
        hlen = 4;
    } else {
        hdr[1] = 127;
        uint64_t l64 = (uint64_t)len;
        for (int i = 0; i < 8; ++i) hdr[9 - i] = (uint8_t)((l64 >> (i * 8)) & 0xFFu);
        hlen = 10;
    }
    return buf_append(&c->tx, hdr, hlen) && buf_append(&c->tx, payload, len);
}

static void send_tcp_close(ws_client_t *c, uint32_t id, uint8_t is_err) {
    uint8_t msg[6];
    msg[0] = MSG_TCP_CLOSE;
    wr_le32(msg + 1, id);
    msg[5] = is_err;
    ws_queue_frame(c, 0x02u, msg, sizeof(msg));
}

static bool flush_buf_to_sock(sock_t s, bytebuf_t *b) {
    while (b->len > 0) {
        int n = (int)send(s, (const char *)b->data, (int)(b->len > 65536 ? 65536 : b->len), 0);
        if (n > 0) {
            buf_consume(b, (size_t)n);
        } else if (n < 0 && sock_would_block()) {
            return true;
        } else {
            return false;
        }
    }
    return true;
}

static tcp_conn_t *find_tcp(ws_client_t *c, uint32_t id) {
    for (int i = 0; i < MAX_TCP_PER_CLI; ++i) {
        if (c->tcp[i].active && c->tcp[i].id == id) return &c->tcp[i];
    }
    return NULL;
}

static tcp_conn_t *alloc_tcp(ws_client_t *c) {
    for (int i = 0; i < MAX_TCP_PER_CLI; ++i) {
        if (!c->tcp[i].active) return &c->tcp[i];
    }
    return NULL;
}

static udp_entry_t *alloc_udp(ws_client_t *c, uint32_t id) {
    time_t oldest_t = 0;
    int oldest_idx = 0;
    for (int i = 0; i < MAX_UDP_PER_CLI; ++i) {
        if (c->udp[i].active && c->udp[i].id == id) return &c->udp[i];
    }
    for (int i = 0; i < MAX_UDP_PER_CLI; ++i) {
        if (!c->udp[i].active) return &c->udp[i];
        if (i == 0 || c->udp[i].expire_at < oldest_t) {
            oldest_t = c->udp[i].expire_at;
            oldest_idx = i;
        }
    }
    close_udp(&c->udp[oldest_idx]);
    return &c->udp[oldest_idx];
}

static void handle_relay_msg(ws_client_t *c, const uint8_t *buf, size_t len) {
    if (len < 5) return;
    uint8_t type = buf[0];
    uint32_t id = rd_le32(buf + 1);

    if (type == MSG_TCP_OPEN && len >= 11) {
        uint16_t dst_port = rd_le16(buf + 5);
        tcp_conn_t *t = alloc_tcp(c);
        if (!t) { send_tcp_close(c, id, 1); return; }

        sock_t s = socket(AF_INET, SOCK_STREAM, 0);
        if (s == INVALID_SOCK) { send_tcp_close(c, id, 1); return; }
        set_nonblocking(s);
        set_nodelay(s);

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(dst_port);
        memcpy(&sa.sin_addr, buf + 7, 4);

        t->active = true;
        t->id = id;
        t->sock = s;
        t->connected = false;
        t->connecting = true;

        int rc = connect(s, (struct sockaddr *)&sa, sizeof(sa));
        if (rc == 0) {
            t->connecting = false;
            t->connected = true;
            uint8_t ok[5];
            ok[0] = MSG_TCP_CONNECTED;
            wr_le32(ok + 1, id);
            ws_queue_frame(c, 0x02u, ok, sizeof(ok));
        } else if (!sock_would_block()) {
            close_tcp(t);
            send_tcp_close(c, id, 1);
        }
    } else if (type == MSG_TCP_DATA) {
        tcp_conn_t *t = find_tcp(c, id);
        if (t && len > 5) {
            buf_append(&t->tx, buf + 5, len - 5);
            if (t->connected) {
                if (!flush_buf_to_sock(t->sock, &t->tx)) {
                    close_tcp(t);
                    send_tcp_close(c, id, 0);
                }
            }
        }
    } else if (type == MSG_TCP_CLOSE) {
        tcp_conn_t *t = find_tcp(c, id);
        if (t) close_tcp(t);
    } else if (type == MSG_UDP_DATA && len >= 11) {
        uint16_t dst_port = rd_le16(buf + 5);
        uint8_t dst_ip[4];
        memcpy(dst_ip, buf + 7, 4);
        if (memcmp(dst_ip, g_virt_dns_ip, 4) == 0 && dst_port == 53) {
            memcpy(dst_ip, g_dns_ip, 4);
        }

        udp_entry_t *u = alloc_udp(c, id);
        if (u->active) close_udp(u);
        sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s == INVALID_SOCK) return;
        set_nonblocking(s);

        u->active = true;
        u->id = id;
        u->sock = s;
        u->expire_at = time(NULL) + UDP_IDLE_SEC;

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(dst_port);
        memcpy(&sa.sin_addr, dst_ip, 4);
        if (sendto(s, (const char *)(buf + 11), (int)(len - 11), 0,
                   (struct sockaddr *)&sa, sizeof(sa)) < 0 && !sock_would_block()) {
            close_udp(u);
        }
    }
}

static bool ci_starts_with(const char *s, const char *prefix) {
    while (*prefix) {
        char a = *s++, b = *prefix++;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

static bool try_ws_handshake(ws_client_t *c) {
    /* Look for end of HTTP headers (\r\n\r\n) */
    const char *raw = (const char *)c->rx.data;
    const char *hdr_end = NULL;
    for (size_t i = 0; i + 3 < c->rx.len; ++i) {
        if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
            hdr_end = raw + i + 4;
            break;
        }
    }
    if (!hdr_end) {
        if (c->rx.len > 8192) c->closing = true;
        return false;
    }

    size_t hlen = (size_t)(hdr_end - raw);
    char key[128];
    key[0] = '\0';

    const char *line = raw;
    while (line < hdr_end) {
        const char *eol = memchr(line, '\n', (size_t)(hdr_end - line));
        size_t llen = eol ? (size_t)(eol - line) : (size_t)(hdr_end - line);
        if (ci_starts_with(line, "sec-websocket-key:")) {
            const char *v = line + 18;
            size_t vlen = llen - 18;
            while (vlen > 0 && (*v == ' ' || *v == '\t')) { v++; vlen--; }
            while (vlen > 0 && (v[vlen - 1] == '\r' || v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
            if (vlen < sizeof(key)) {
                memcpy(key, v, vlen);
                key[vlen] = '\0';
            }
        }
        if (!eol) break;
        line = eol + 1;
    }

    buf_consume(&c->rx, hlen);

    if (key[0] == '\0') {
        static const char resp[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 36\r\nConnection: close\r\n\r\n"
            "rvemu WebSocket net relay is running";
        buf_append(&c->tx, (const uint8_t *)resp, sizeof(resp) - 1);
        c->closing = true;
        return true;
    }

    char concat[256];
    snprintf(concat, sizeof(concat), "%s%s", key, WS_GUID);
    uint8_t digest[20];
    sha1_digest((const uint8_t *)concat, strlen(concat), digest);
    char accept[64];
    base64_encode(digest, sizeof(digest), accept);

    char resp[256];
    int rlen = snprintf(resp, sizeof(resp),
                        "HTTP/1.1 101 Switching Protocols\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Accept: %s\r\n\r\n",
                        accept);
    buf_append(&c->tx, (const uint8_t *)resp, (size_t)rlen);
    c->ws_ready = true;
    printf("[relay] client connected\n");
    fflush(stdout);
    return true;
}

static void process_ws_frames(ws_client_t *c) {
    while (c->rx.len >= 2 && !c->closing) {
        uint8_t b0 = c->rx.data[0];
        uint8_t b1 = c->rx.data[1];
        bool fin = (b0 & 0x80u) != 0;
        uint8_t opcode = b0 & 0x0Fu;
        bool masked = (b1 & 0x80u) != 0;
        uint64_t len = b1 & 0x7Fu;
        size_t off = 2;

        if (len == 126) {
            if (c->rx.len < 4) return;
            len = ((uint64_t)c->rx.data[2] << 8) | c->rx.data[3];
            off = 4;
        } else if (len == 127) {
            if (c->rx.len < 10) return;
            len = 0;
            for (int i = 0; i < 8; ++i) len = (len << 8) | c->rx.data[2 + i];
            off = 10;
        }

        if (len > MAX_WS_PAYLOAD) { c->closing = true; return; }
        size_t mask_len = masked ? 4 : 0;
        if (c->rx.len < off + mask_len + (size_t)len) return;

        uint8_t mask[4] = {0, 0, 0, 0};
        if (masked) {
            memcpy(mask, c->rx.data + off, 4);
            off += 4;
        }

        uint8_t *payload = c->rx.data + off;
        if (masked) {
            for (size_t i = 0; i < (size_t)len; ++i) payload[i] ^= mask[i & 3];
        }

        if (opcode == 0x08u) { /* Close */
            ws_queue_frame(c, 0x08u, NULL, 0);
            c->closing = true;
            buf_consume(&c->rx, off + (size_t)len);
            return;
        } else if (opcode == 0x09u) { /* Ping */
            ws_queue_frame(c, 0x0Au, payload, (size_t)len);
        } else if (opcode == 0x0Au) { /* Pong */
        } else if (opcode == 0x02u || opcode == 0x00u) {
            if (opcode == 0x02u) {
                c->frag_opcode = 0x02u;
                c->frag.len = 0;
            }
            if (c->frag_opcode == 0x02u) {
                if (len == 0 && fin && opcode == 0x02u) {
                    /* ignore empty frame */
                } else {
                    buf_append(&c->frag, payload, (size_t)len);
                }
                if (fin) {
                    handle_relay_msg(c, c->frag.data, c->frag.len);
                    c->frag.len = 0;
                    c->frag_opcode = 0;
                }
            }
        }

        buf_consume(&c->rx, off + (size_t)len);
    }
}

static bool parse_ipv4(const char *s, uint8_t out[4]) {
    struct in_addr a;
    if (inet_pton(AF_INET, s, &a) != 1) return false;
    memcpy(out, &a, 4);
    return true;
}

int main(int argc, char **argv) {
    const char *host = "127.0.0.1";
    int port = 8787;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
            if (port <= 0 || port > 65535) port = 8787;
        } else if (strcmp(argv[i], "--dns") == 0 && i + 1 < argc) {
            if (!parse_ipv4(argv[++i], g_dns_ip)) {
                fprintf(stderr, "error: invalid --dns IPv4 address\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: rvemu-net-relay [--host 127.0.0.1] [--port 8787] [--dns 223.5.5.5]\n");
            return 0;
        }
    }

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "error: WSAStartup failed\n");
        return 1;
    }
#else
    signal(SIGPIPE, SIG_IGN);
#endif

    for (int i = 0; i < MAX_CLIENTS; ++i) g_clients[i].sock = INVALID_SOCK;

    sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == INVALID_SOCK) {
        fprintf(stderr, "error: socket() failed\n");
        return 1;
    }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        fprintf(stderr, "error: invalid --host IPv4 address '%s'\n", host);
        close_sock(srv);
        return 1;
    }
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "error: cannot bind %s:%d (port already in use?)\n", host, port);
        close_sock(srv);
        return 1;
    }
    if (listen(srv, 8) != 0) {
        fprintf(stderr, "error: listen() failed\n");
        close_sock(srv);
        return 1;
    }
    set_nonblocking(srv);

    printf("[relay] listening on ws://%s:%d (upstream DNS: %u.%u.%u.%u)\n",
           host, port, g_dns_ip[0], g_dns_ip[1], g_dns_ip[2], g_dns_ip[3]);
    printf("[relay] press Ctrl+C to stop.\n");
    fflush(stdout);

    uint8_t io_buf[32768];
    uint8_t frame_buf[5 + 32768];

    for (;;) {
        fd_set rfds, wfds, efds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        sock_t maxfd = srv;
        FD_SET(srv, &rfds);

        time_t now = time(NULL);
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            ws_client_t *c = &g_clients[i];
            if (!c->active) continue;
            if (!c->closing) {
                FD_SET(c->sock, &rfds);
                if (c->sock > maxfd) maxfd = c->sock;
            }
            if (c->tx.len > 0) {
                FD_SET(c->sock, &wfds);
                if (c->sock > maxfd) maxfd = c->sock;
            }
            for (int j = 0; j < MAX_TCP_PER_CLI; ++j) {
                tcp_conn_t *t = &c->tcp[j];
                if (!t->active) continue;
                if (t->connecting) {
                    FD_SET(t->sock, &wfds);
                    FD_SET(t->sock, &efds);
                    if (t->sock > maxfd) maxfd = t->sock;
                } else {
                    FD_SET(t->sock, &rfds);
                    if (t->tx.len > 0) FD_SET(t->sock, &wfds);
                    if (t->sock > maxfd) maxfd = t->sock;
                }
            }
            for (int j = 0; j < MAX_UDP_PER_CLI; ++j) {
                udp_entry_t *u = &c->udp[j];
                if (!u->active) continue;
                if (now >= u->expire_at) {
                    close_udp(u);
                    continue;
                }
                FD_SET(u->sock, &rfds);
                if (u->sock > maxfd) maxfd = u->sock;
            }
        }

        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        int ready = select((int)maxfd + 1, &rfds, &wfds, &efds, &tv);
        if (ready < 0) continue;

        /* Accept new WebSocket client */
        if (FD_ISSET(srv, &rfds)) {
            sock_t cs = accept(srv, NULL, NULL);
            if (cs != INVALID_SOCK) {
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; ++i) {
                    if (!g_clients[i].active) { slot = i; break; }
                }
                if (slot < 0) {
                    close_sock(cs);
                } else {
                    set_nonblocking(cs);
                    set_nodelay(cs);
                    g_clients[slot].active = true;
                    g_clients[slot].sock = cs;
                }
            }
        }

        /* Service active clients */
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            ws_client_t *c = &g_clients[i];
            if (!c->active) continue;

            if (!c->closing && FD_ISSET(c->sock, &rfds)) {
                int n = (int)recv(c->sock, (char *)io_buf, sizeof(io_buf), 0);
                if (n > 0) {
                    buf_append(&c->rx, io_buf, (size_t)n);
                    if (!c->ws_ready) try_ws_handshake(c);
                    if (c->ws_ready) process_ws_frames(c);
                } else if (n == 0 || !sock_would_block()) {
                    close_client(c);
                    continue;
                }
            }

            if (c->tx.len > 0 && FD_ISSET(c->sock, &wfds)) {
                if (!flush_buf_to_sock(c->sock, &c->tx)) {
                    close_client(c);
                    continue;
                }
            }

            /* Upstream TCP sockets */
            for (int j = 0; j < MAX_TCP_PER_CLI; ++j) {
                tcp_conn_t *t = &c->tcp[j];
                if (!t->active) continue;
                if (t->connecting) {
                    if (FD_ISSET(t->sock, &wfds) || FD_ISSET(t->sock, &efds)) {
                        int err = 0;
                        socklen_t elen = sizeof(err);
                        getsockopt(t->sock, SOL_SOCKET, SO_ERROR, (char *)&err, &elen);
                        if (err != 0 || FD_ISSET(t->sock, &efds)) {
                            uint32_t id = t->id;
                            close_tcp(t);
                            send_tcp_close(c, id, 1);
                            continue;
                        }
                        t->connecting = false;
                        t->connected = true;
                        uint8_t ok[5];
                        ok[0] = MSG_TCP_CONNECTED;
                        wr_le32(ok + 1, t->id);
                        ws_queue_frame(c, 0x02u, ok, sizeof(ok));
                        if (t->tx.len > 0 && !flush_buf_to_sock(t->sock, &t->tx)) {
                            uint32_t id = t->id;
                            close_tcp(t);
                            send_tcp_close(c, id, 0);
                            continue;
                        }
                    }
                    continue;
                }
                if (t->tx.len > 0 && FD_ISSET(t->sock, &wfds)) {
                    if (!flush_buf_to_sock(t->sock, &t->tx)) {
                        uint32_t id = t->id;
                        close_tcp(t);
                        send_tcp_close(c, id, 0);
                        continue;
                    }
                }
                if (FD_ISSET(t->sock, &rfds)) {
                    int n = (int)recv(t->sock, (char *)io_buf, sizeof(io_buf), 0);
                    if (n > 0) {
                        frame_buf[0] = MSG_TCP_DATA;
                        wr_le32(frame_buf + 1, t->id);
                        memcpy(frame_buf + 5, io_buf, (size_t)n);
                        ws_queue_frame(c, 0x02u, frame_buf, 5u + (size_t)n);
                    } else if (n == 0 || !sock_would_block()) {
                        uint32_t id = t->id;
                        close_tcp(t);
                        send_tcp_close(c, id, 0);
                    }
                }
            }

            /* Upstream UDP sockets */
            for (int j = 0; j < MAX_UDP_PER_CLI; ++j) {
                udp_entry_t *u = &c->udp[j];
                if (!u->active) continue;
                if (FD_ISSET(u->sock, &rfds)) {
                    struct sockaddr_in from;
                    socklen_t flen = sizeof(from);
                    int n = (int)recvfrom(u->sock, (char *)io_buf, sizeof(io_buf), 0,
                                          (struct sockaddr *)&from, &flen);
                    if (n > 0) {
                        uint8_t out[11 + 32768];
                        out[0] = MSG_UDP_DATA;
                        wr_le32(out + 1, u->id);
                        wr_le16(out + 5, ntohs(from.sin_port));
                        memcpy(out + 7, &from.sin_addr, 4);
                        memcpy(out + 11, io_buf, (size_t)n);
                        ws_queue_frame(c, 0x02u, out, 11u + (size_t)n);
                    }
                    close_udp(u);
                }
            }

            /* Immediately try flushing queued WS TX */
            if (c->tx.len > 0) {
                if (!flush_buf_to_sock(c->sock, &c->tx)) {
                    close_client(c);
                    continue;
                }
            }
            if (c->closing && c->tx.len == 0) {
                printf("[relay] client disconnected\n");
                fflush(stdout);
                close_client(c);
            }
        }
    }

    close_sock(srv);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
