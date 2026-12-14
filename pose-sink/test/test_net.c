/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Amodo Design Ltd */

/*
 * The sink protocol's transport (sink_net.c): the 5-byte frame header on the
 * wire, the per-type body limits, and what a receiver reports when its peer
 * stalls or goes away.  Framing cases run over a socketpair, so they need no
 * port; one case goes over loopback TCP for listen/accept/connect and the
 * socket options every connection must carry.
 */

#include "sink_net.h"
#include "sink_proto.h"
#include "check.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static uint8_t *g_rx;                          /* from sink_net_alloc_rx */
static uint8_t  g_big[SINK_MAX_LABEL_BODY + 5 + 1];

static void pair(int sv[2])
{
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        perror("socketpair");
        exit(2);
    }
}

static void write_all(int fd, const uint8_t *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n <= 0) {
            perror("write");
            exit(2);
        }
        buf += n;
        len -= (size_t)n;
    }
}

/* Read until len bytes or end of stream; returns how many arrived. */
static size_t read_upto(int fd, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    return got;
}

static size_t frame(uint8_t *out, uint8_t type, uint32_t len)
{
    out[0] = type;
    out[1] = (uint8_t)(len >> 24); out[2] = (uint8_t)(len >> 16);
    out[3] = (uint8_t)(len >> 8);  out[4] = (uint8_t)len;
    for (uint32_t i = 0; i < len; i++)
        out[5 + i] = (uint8_t)(i * 31 + type);
    return 5 + (size_t)len;
}

/* Write buf from a child process, pausing between pieces of `piece` bytes
 * (0: all at once), then close.  For frames larger than a socket buffer, and
 * for making the receiver see short reads. */
static pid_t writer(int fd, int other, const uint8_t *buf, size_t len, size_t piece)
{
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        exit(2);
    }
    if (pid == 0) {
        close(other);
        if (piece == 0)
            piece = len;
        for (size_t at = 0; at < len; at += piece) {
            write_all(fd, buf + at, len - at < piece ? len - at : piece);
            if (piece < len)
                usleep(1000);
        }
        _exit(0);
    }
    return pid;
}

static void reap(pid_t pid)
{
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* ── sending ─────────────────────────────────────────────────────────────── */

static void send_writes_header_then_payload(void)
{
    int sv[2];
    pair(sv);
    uint8_t payload[12], wire[64];
    int n = sink_enc_challenge(payload, sizeof(payload), 3, 1ull << 40);
    CHECK_INT(n, 12);
    CHECK_INT(sink_net_send(sv[0], SINK_MSG_CHALLENGE, payload, (uint32_t)n), 0);
    close(sv[0]);

    const uint8_t want[] = { 0x17, 0x00, 0x00, 0x00, 0x0c,
                             0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
    CHECK_INT(read_upto(sv[1], wire, sizeof(wire)), sizeof(want));
    CHECK_MEM(wire, want, sizeof(want));
    close(sv[1]);
}

static void send_empty_payload(void)
{
    int sv[2];
    pair(sv);
    uint8_t wire[16];
    CHECK_INT(sink_net_send(sv[0], 0x42, NULL, 0), 0);
    close(sv[0]);
    const uint8_t want[] = { 0x42, 0x00, 0x00, 0x00, 0x00 };
    CHECK_INT(read_upto(sv[1], wire, sizeof(wire)), sizeof(want));
    CHECK_MEM(wire, want, sizeof(want));
    close(sv[1]);
}

/* send2 is one frame: the header carries the combined length. */
static void send2_is_one_frame(void)
{
    int sv[2];
    pair(sv);
    uint8_t hdr[SINK_LABEL_DATA_HDR], labels[2 * SINK_LABEL_BYTES], wire[128];
    CHECK_INT(sink_enc_label_data_header(hdr, sizeof(hdr), 1, 64), SINK_LABEL_DATA_HDR);
    for (size_t i = 0; i < sizeof(labels); i++)
        labels[i] = (uint8_t)(0x80 + i);
    CHECK_INT(sink_net_send2(sv[0], SINK_MSG_LABEL_DATA, hdr, sizeof(hdr), labels, sizeof(labels)), 0);
    close(sv[0]);

    CHECK_INT(read_upto(sv[1], wire, sizeof(wire)), 5 + sizeof(hdr) + sizeof(labels));
    const uint8_t want[] = { 0x14, 0x00, 0x00, 0x00, 0x4c };
    CHECK_MEM(wire, want, sizeof(want));
    CHECK_MEM(wire + 5, hdr, sizeof(hdr));
    CHECK_MEM(wire + 5 + sizeof(hdr), labels, sizeof(labels));
    close(sv[1]);
}

/* A peer that is gone is an error return, never a SIGPIPE: a daemon that is
 * PID 1 must reach its fail-safe, not die. */
static void send_to_a_closed_peer_fails(void)
{
    int sv[2];
    pair(sv);
    close(sv[1]);
    uint8_t payload[4] = { 0 };
    CHECK_INT(sink_net_send(sv[0], SINK_MSG_STREAM_END, payload, sizeof(payload)), -1);
    close(sv[0]);
}

/* ── receiving ───────────────────────────────────────────────────────────── */

static void recv_returns_type_and_payload(void)
{
    int sv[2];
    pair(sv);
    uint8_t wire[5 + 40];
    size_t  n = frame(wire, SINK_MSG_COVERAGE, 40);
    write_all(sv[0], wire, n);
    write_all(sv[0], wire, n);                 /* two frames back to back */

    for (int i = 0; i < 2; i++) {
        uint8_t  type = 0;
        uint32_t len = 0;
        CHECK_INT(sink_net_recv(sv[1], &type, g_rx, SINK_MAX_LABEL_BODY, &len, 0), 0);
        CHECK_INT(type, SINK_MSG_COVERAGE);
        CHECK_INT(len, 40);
        CHECK_MEM(g_rx, wire + 5, 40);
    }
    close(sv[0]);
    close(sv[1]);
}

static void recv_empty_frame(void)
{
    int sv[2];
    pair(sv);
    uint8_t wire[5];
    write_all(sv[0], wire, frame(wire, 0x42, 0));
    uint8_t  type = 0;
    uint32_t len = 99;
    CHECK_INT(sink_net_recv(sv[1], &type, g_rx, SINK_MAX_LABEL_BODY, &len, 0), 0);
    CHECK_INT(type, 0x42);
    CHECK_INT(len, 0);
    close(sv[0]);
    close(sv[1]);
}

/* TCP is a byte stream: a frame may arrive in any number of pieces. */
static void recv_reassembles_a_frame_sent_in_pieces(void)
{
    int sv[2];
    pair(sv);
    uint8_t wire[5 + 48];
    size_t  n = frame(wire, SINK_MSG_SESSION_INIT, 48);
    pid_t   pid = writer(sv[0], sv[1], wire, n, 1);
    close(sv[0]);

    uint8_t  type = 0;
    uint32_t len = 0;
    CHECK_INT(sink_net_recv(sv[1], &type, g_rx, SINK_MAX_LABEL_BODY, &len, 5), 0);
    CHECK_INT(type, SINK_MSG_SESSION_INIT);
    CHECK_INT(len, 48);
    CHECK_MEM(g_rx, wire + 5, 48);
    reap(pid);
    close(sv[1]);
}

/* The largest frame of each class is received whole; one byte more is
 * refused from the header alone. */
static void recv_enforces_the_body_limit_for_the_type(void)
{
    struct { uint8_t type; uint32_t len; int want; } cases[] = {
        { SINK_MSG_LABEL_DATA, SINK_MAX_LABEL_BODY,     0 },
        { SINK_MSG_LABEL_DATA, SINK_MAX_LABEL_BODY + 1, -1 },
        { SINK_MSG_INVENTORY,  SINK_MAX_CTRL_BODY,      0 },
        { SINK_MSG_INVENTORY,  SINK_MAX_CTRL_BODY + 1,  -1 },
        { SINK_MSG_CHALLENGE,  SINK_MAX_LABEL_BODY,     -1 },   /* only LabelData gets the large limit */
        { 0x00,                SINK_MAX_CTRL_BODY + 1,  -1 },
        { SINK_MSG_LABEL_DATA, 0xffffffffu,             -1 },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        int sv[2];
        pair(sv);
        pid_t    pid = 0;
        uint8_t  type = 0;
        uint32_t len = 0;
        if (cases[c].want == 0) {
            size_t n = frame(g_big, cases[c].type, cases[c].len);
            pid = writer(sv[0], sv[1], g_big, n, 0);
        } else {
            uint8_t hdr[5] = { cases[c].type, (uint8_t)(cases[c].len >> 24), (uint8_t)(cases[c].len >> 16),
                               (uint8_t)(cases[c].len >> 8), (uint8_t)cases[c].len };
            write_all(sv[0], hdr, sizeof(hdr));
        }
        int rc = sink_net_recv(sv[1], &type, g_rx, SINK_MAX_LABEL_BODY, &len, 5);
        if (rc != cases[c].want) {
            check_fail(__FILE__, __LINE__, "wrong result for a frame at the body limit");
            fprintf(stderr, "    type 0x%02x, %u bytes: got %d, want %d\n", cases[c].type, cases[c].len,
                    rc, cases[c].want);
        }
        if (rc == 0) {
            CHECK_INT(type, cases[c].type);
            CHECK_INT(len, cases[c].len);
            CHECK_MEM(g_rx, g_big + 5, cases[c].len);
        }
        if (pid)
            reap(pid);
        close(sv[0]);
        close(sv[1]);
    }
}

/* A frame within the protocol limit but larger than the caller's buffer. */
static void recv_refuses_a_frame_larger_than_the_buffer(void)
{
    int sv[2];
    pair(sv);
    uint8_t wire[5 + 64], small[32], type;
    uint32_t len;
    write_all(sv[0], wire, frame(wire, SINK_MSG_ERROR, 64));
    CHECK_INT(sink_net_recv(sv[1], &type, small, sizeof(small), &len, 5), -1);
    close(sv[0]);
    close(sv[1]);
}

/* A peer that closes is -1 wherever in a frame it happens: a sink that has
 * accepted a session takes its fail-safe on this. */
static void recv_reports_a_closed_peer(void)
{
    uint8_t wire[5 + 32];
    frame(wire, SINK_MSG_LABEL, 32);
    const size_t cuts[] = { 0, 3, 5, 5 + 31 };   /* nothing, mid-header, no body, mid-body */
    for (size_t c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++) {
        int sv[2];
        pair(sv);
        write_all(sv[0], wire, cuts[c]);
        close(sv[0]);
        uint8_t  type;
        uint32_t len;
        CHECK_INT(sink_net_recv(sv[1], &type, g_rx, SINK_MAX_LABEL_BODY, &len, 5), -1);
        close(sv[1]);
    }
}

/* A silent peer is -2, told apart from a lost one, before and inside a frame. */
static void recv_times_out_on_silence(void)
{
    int sv[2];
    pair(sv);
    uint8_t  wire[5 + 32], type;
    uint32_t len;
    frame(wire, SINK_MSG_LABEL, 32);

    CHECK_INT(sink_net_recv(sv[1], &type, g_rx, SINK_MAX_LABEL_BODY, &len, 1), -2);
    write_all(sv[0], wire, 5 + 10);            /* header and part of the body, then nothing */
    CHECK_INT(sink_net_recv(sv[1], &type, g_rx, SINK_MAX_LABEL_BODY, &len, 1), -2);
    close(sv[0]);
    close(sv[1]);
}

/* The label bytes of a received LabelData frame must be 64-byte aligned: a
 * RAM target on arm64 is Device memory and takes aligned stores only. */
static void rx_buffer_aligns_label_bytes(void)
{
    CHECK_INT((uintptr_t)(g_rx + SINK_LABEL_DATA_HDR) % 64, 0);

    sink_label_data_t hdr;
    const uint8_t    *data;
    size_t            data_len;
    memset(g_rx, 0, SINK_LABEL_DATA_HDR + SINK_LABEL_BYTES);
    CHECK_INT(sink_dec_label_data(g_rx, SINK_LABEL_DATA_HDR + SINK_LABEL_BYTES, &hdr, &data, &data_len), 0);
    CHECK_INT((uintptr_t)data % 64, 0);
}

/* ── TCP ─────────────────────────────────────────────────────────────────── */

/* A port nothing is listening on right now. */
static void free_port(char out[8])
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    socklen_t alen = sizeof(a);
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        getsockname(fd, (struct sockaddr *)&a, &alen) != 0) {
        perror("free_port");
        exit(2);
    }
    close(fd);
    snprintf(out, 8, "%u", ntohs(a.sin_port));
}

static int sockopt(int fd, int level, int name)
{
    int v = -1;
    socklen_t len = sizeof(v);
    getsockopt(fd, level, name, &v, &len);
    return v;
}

/* Every connection, whichever end made it: no Nagle delay on the small
 * Challenge/Label frames the verifier times, and keepalive in place of an
 * idle timeout. */
static void check_connection_options(int fd)
{
    CHECK(sockopt(fd, IPPROTO_TCP, TCP_NODELAY) != 0);
    CHECK(sockopt(fd, SOL_SOCKET, SO_KEEPALIVE) != 0);
    CHECK_INT(sockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE), SINK_KEEPALIVE_IDLE_S);
    CHECK_INT(sockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL), SINK_KEEPALIVE_INTVL_S);
    CHECK_INT(sockopt(fd, IPPROTO_TCP, TCP_KEEPCNT), SINK_KEEPALIVE_CNT);
    CHECK_INT(sockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT),
              (SINK_KEEPALIVE_IDLE_S + SINK_KEEPALIVE_INTVL_S * SINK_KEEPALIVE_CNT) * 1000);
}

static void tcp_listen_connect_accept(void)
{
    char port[8];
    free_port(port);
    int lfd = sink_net_listen(port);
    CHECK(lfd >= 0);
    if (lfd < 0)
        return;
    int cfd = sink_net_connect("127.0.0.1", port, 0);
    CHECK(cfd >= 0);
    int afd = cfd >= 0 ? sink_net_accept(lfd) : -1;
    CHECK(afd >= 0);
    if (afd >= 0) {
        check_connection_options(cfd);
        check_connection_options(afd);

        /* A request one way and its reply the other. */
        uint8_t  tx[16], type = 0;
        uint32_t len = 0;
        uint16_t version = 0;
        int n = sink_enc_inventory_request(tx, sizeof(tx), SINK_PROTO_VERSION);
        CHECK_INT(sink_net_send(cfd, SINK_MSG_INVENTORY_REQUEST, tx, (uint32_t)n), 0);
        CHECK_INT(sink_net_recv(afd, &type, g_rx, SINK_MAX_LABEL_BODY, &len, 5), 0);
        CHECK_INT(type, SINK_MSG_INVENTORY_REQUEST);
        CHECK_INT(sink_dec_inventory_request(g_rx, len, &version), 0);
        CHECK_INT(version, SINK_PROTO_VERSION);

        char reason[SINK_REASON_MAX];
        n = sink_enc_error(tx, sizeof(tx), "boom");
        CHECK_INT(sink_net_send(afd, SINK_MSG_ERROR, tx, (uint32_t)n), 0);
        CHECK_INT(sink_net_recv(cfd, &type, g_rx, SINK_MAX_LABEL_BODY, &len, 5), 0);
        CHECK_INT(type, SINK_MSG_ERROR);
        CHECK_INT(sink_dec_error(g_rx, len, reason), 0);
        CHECK_STR(reason, "boom");

        /* The sink closing is what its peer sees as a lost connection. */
        sink_net_close(&afd);
        CHECK_INT(afd, -1);
        CHECK_INT(sink_net_recv(cfd, &type, g_rx, SINK_MAX_LABEL_BODY, &len, 5), -1);
    }
    sink_net_close(&cfd);
    sink_net_close(&cfd);                      /* closing a closed socket is a no-op */
    CHECK_INT(cfd, -1);
    sink_net_close(&lfd);
}

static void bad_endpoints_are_refused(void)
{
    CHECK_INT(sink_net_listen(""), -1);
    CHECK_INT(sink_net_listen("0"), -1);
    CHECK_INT(sink_net_listen("65536"), -1);
    CHECK_INT(sink_net_listen("7776x"), -1);
    CHECK_INT(sink_net_connect("localhost", "7776", 0), -1);      /* numeric addresses only */
    CHECK_INT(sink_net_connect("127.0.0.1", "port", 0), -1);

    /* Nothing listening and no time allowed for it to start. */
    char port[8];
    free_port(port);
    CHECK_INT(sink_net_connect("127.0.0.1", port, 0), -1);
}

int main(void)
{
    g_rx = sink_net_alloc_rx();
    if (!g_rx) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }
    RUN(send_writes_header_then_payload);
    RUN(send_empty_payload);
    RUN(send2_is_one_frame);
    RUN(send_to_a_closed_peer_fails);
    RUN(recv_returns_type_and_payload);
    RUN(recv_empty_frame);
    RUN(recv_reassembles_a_frame_sent_in_pieces);
    RUN(recv_enforces_the_body_limit_for_the_type);
    RUN(recv_refuses_a_frame_larger_than_the_buffer);
    RUN(recv_reports_a_closed_peer);
    RUN(recv_times_out_on_silence);
    RUN(rx_buffer_aligns_label_bytes);
    RUN(tcp_listen_connect_accept);
    RUN(bad_endpoints_are_refused);
    return check_result();
}
