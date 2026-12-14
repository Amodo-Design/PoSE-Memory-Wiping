/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Amodo Design Ltd */

/*
 * The sink protocol codec (sink_proto.c) against the wire format that
 * sink_proto.h documents.
 *
 *   - Every message has a hand-written byte vector: the encoder must produce
 *     exactly those bytes and the decoder must turn them back into the same
 *     values.  The vectors are written from the header's description, not
 *     produced by the encoder, so they pin the format itself.
 *   - Decoders are strict: every truncation of a valid payload and any
 *     trailing byte is refused, as are over-long strings and counts past the
 *     protocol limits.
 *   - Encoders never write past the capacity they are given.
 */

#include "sink_proto.h"
#include "check.h"

#include <stdlib.h>

/* Large structures, kept off the stack. */
static sink_inventory_t g_inv, g_inv2;
static sink_coverage_t  g_cov, g_cov2;
static uint8_t          g_buf[SINK_MAX_CTRL_BODY + 16];

/* ── the wire vectors ────────────────────────────────────────────────────── */

static const uint8_t V_INVENTORY_REQUEST[] = { 0x00, 0x03 };

/* Two entries: this machine's RAM region and a downstream sink's disk. */
static const uint8_t V_INVENTORY[] = {
    0x00, 0x00, 0x00, 0x02,                                 /* count */
    0x00,                                                   /* kind: RAM */
    0x00, 0x00,                                             /* node "" */
    0x00, 0x03, 'r', 'a', 'm',                              /* name */
    0x00, 0x00, 0x00, 0x02, 0xc0, 0x00, 0x00, 0x00,         /* base 0x2c0000000 */
    0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,         /* size 64 MiB */
    0x00, 0x00, 0x00, 0x00,                                 /* sector 0 */
    0x01,                                                   /* kind: disk */
    0x00, 0x04, 'd', 'p', 'u', '0',                         /* node */
    0x00, 0x08, '/', 'd', 'e', 'v', '/', 's', 'd', 'a',     /* name */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,         /* base 0 */
    0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,         /* size 4 GiB */
    0x00, 0x00, 0x02, 0x00,                                 /* sector 512 */
};

static const uint8_t V_SESSION_INIT[] = {
    0x00, 0x00, 0x00, 0x07,                                 /* session */
    0x00, 0x04, 'd', 'p', 'u', '0',                         /* node */
    0x00, 0x03, 'r', 'a', 'm',                              /* target */
    0x00, 0x00, 0x00, 0x03, 0x37, 0x67, 0x20, 0x00,         /* base 0x337672000 */
    0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,         /* size 64 MiB */
    0x00, 0x00, 0x04, 0x00,                                 /* chunk_blocks 1024 */
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,         /* seed */
    0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    0x02,                                                   /* algo: aes_prf */
};

static const uint8_t V_INIT_ACK_OK[]  = { 0x01, 0x00, 0x00 };
static const uint8_t V_INIT_ACK_ERR[] = { 0x00, 0x00, 0x02, 'n', 'o' };

static const uint8_t V_LABEL_DATA_HEADER[] = {
    0x01, 0x02, 0x03, 0x04,                                 /* session */
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,         /* offset */
};

static const uint8_t V_STREAM_END[] = { 0x00, 0x00, 0x00, 0x05 };

static const uint8_t V_COVERAGE[] = {
    0x00, 0x00, 0x00, 0x01,                                 /* region_count */
    0x00, 0x00, 0x00, 0x02, 0xc0, 0x00, 0x00, 0x00,         /* phys_base 0x2c0000000 */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00,         /* block_count 2^21 */
};

static const uint8_t V_PROGRESS[] = {
    0x00, 0x00, 0x00, 0x04,                                 /* session */
    0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,         /* bytes_done */
};

static const uint8_t V_CHALLENGE[] = {
    0x00, 0x00, 0x00, 0x03,                                 /* session */
    0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,         /* block_index 2^40 */
};

static const uint8_t V_LABEL[SINK_LABEL_BYTES] = {
    0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
    0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf,
};

static const uint8_t V_FINISH[] = { 0x02, 0x00, 0x02, 'o', 'k' };   /* reboot, "ok" */
static const uint8_t V_ERROR[]  = { 0x00, 0x04, 'b', 'o', 'o', 'm' };

/* The values those vectors stand for. */
static void example_inventory(sink_inventory_t *inv)
{
    memset(inv, 0, sizeof(*inv));
    inv->count = 2;
    inv->targets[0].kind = SINK_TARGET_RAM;
    strcpy(inv->targets[0].name, "ram");
    inv->targets[0].base = 0x2c0000000ull;
    inv->targets[0].size = 64ull << 20;
    inv->targets[1].kind = SINK_TARGET_DISK;
    strcpy(inv->targets[1].node, "dpu0");
    strcpy(inv->targets[1].name, "/dev/sda");
    inv->targets[1].size   = 4ull << 30;
    inv->targets[1].sector = 512;
}

static sink_session_init_t example_session_init(void)
{
    sink_session_init_t init;
    memset(&init, 0, sizeof(init));
    init.session = 7;
    strcpy(init.node, "dpu0");
    strcpy(init.target, "ram");
    init.base         = 0x337672000ull;
    init.size         = 64ull << 20;
    init.chunk_blocks = 1024;
    for (int i = 0; i < SINK_SEED_BYTES; i++)
        init.seed[i] = (uint8_t)i;
    init.algo = SINK_ALGO_AES_PRF;
    return init;
}

/* An encoder's result against a vector. */
#define CHECK_ENCODES(n, vec) do { \
    CHECK_INT((n), sizeof(vec)); \
    CHECK_MEM(g_buf, (vec), sizeof(vec)); \
    } while (0)

/* ── wire format, both directions ────────────────────────────────────────── */

static void inventory_request_wire(void)
{
    CHECK_ENCODES(sink_enc_inventory_request(g_buf, sizeof(g_buf), 3), V_INVENTORY_REQUEST);
    uint16_t version = 0;
    CHECK_INT(sink_dec_inventory_request(V_INVENTORY_REQUEST, sizeof(V_INVENTORY_REQUEST), &version), 0);
    CHECK_INT(version, 3);
}

static void inventory_wire(void)
{
    example_inventory(&g_inv);
    CHECK_ENCODES(sink_enc_inventory(g_buf, sizeof(g_buf), &g_inv), V_INVENTORY);

    memset(&g_inv2, 0xff, sizeof(g_inv2));
    CHECK_INT(sink_dec_inventory(V_INVENTORY, sizeof(V_INVENTORY), &g_inv2), 0);
    CHECK_INT(g_inv2.count, 2);
    for (uint32_t i = 0; i < 2; i++) {
        CHECK_INT(g_inv2.targets[i].kind, g_inv.targets[i].kind);
        CHECK_STR(g_inv2.targets[i].node, g_inv.targets[i].node);
        CHECK_STR(g_inv2.targets[i].name, g_inv.targets[i].name);
        CHECK_U64(g_inv2.targets[i].base, g_inv.targets[i].base);
        CHECK_U64(g_inv2.targets[i].size, g_inv.targets[i].size);
        CHECK_INT(g_inv2.targets[i].sector, g_inv.targets[i].sector);
    }
}

static void session_init_wire(void)
{
    sink_session_init_t init = example_session_init();
    CHECK_ENCODES(sink_enc_session_init(g_buf, sizeof(g_buf), &init), V_SESSION_INIT);

    sink_session_init_t out;
    memset(&out, 0xff, sizeof(out));
    CHECK_INT(sink_dec_session_init(V_SESSION_INIT, sizeof(V_SESSION_INIT), &out), 0);
    CHECK_INT(out.session, 7);
    CHECK_STR(out.node, "dpu0");
    CHECK_STR(out.target, "ram");
    CHECK_U64(out.base, 0x337672000ull);
    CHECK_U64(out.size, 64ull << 20);
    CHECK_INT(out.chunk_blocks, 1024);
    CHECK_MEM(out.seed, init.seed, SINK_SEED_BYTES);
    CHECK_INT(out.algo, SINK_ALGO_AES_PRF);
}

static void init_ack_wire(void)
{
    CHECK_ENCODES(sink_enc_init_ack(g_buf, sizeof(g_buf), SINK_STATUS_OK, ""), V_INIT_ACK_OK);
    CHECK_ENCODES(sink_enc_init_ack(g_buf, sizeof(g_buf), SINK_STATUS_OK, NULL), V_INIT_ACK_OK);
    CHECK_ENCODES(sink_enc_init_ack(g_buf, sizeof(g_buf), SINK_STATUS_ERROR, "no"), V_INIT_ACK_ERR);

    sink_init_ack_t ack;
    memset(&ack, 0xff, sizeof(ack));
    CHECK_INT(sink_dec_init_ack(V_INIT_ACK_OK, sizeof(V_INIT_ACK_OK), &ack), 0);
    CHECK_INT(ack.status, SINK_STATUS_OK);
    CHECK_STR(ack.error, "");
    CHECK_INT(sink_dec_init_ack(V_INIT_ACK_ERR, sizeof(V_INIT_ACK_ERR), &ack), 0);
    CHECK_INT(ack.status, SINK_STATUS_ERROR);
    CHECK_STR(ack.error, "no");
}

static void label_data_wire(void)
{
    CHECK_INT(sizeof(V_LABEL_DATA_HEADER), SINK_LABEL_DATA_HDR);
    CHECK_ENCODES(sink_enc_label_data_header(g_buf, sizeof(g_buf), 0x01020304u, 0x1122334455667788ull),
                  V_LABEL_DATA_HEADER);

    /* A frame is the header followed by the labels; the decoder points at
     * them in place rather than copying. */
    uint8_t frame[SINK_LABEL_DATA_HDR + 2 * SINK_LABEL_BYTES];
    memcpy(frame, V_LABEL_DATA_HEADER, SINK_LABEL_DATA_HDR);
    memcpy(frame + SINK_LABEL_DATA_HDR, V_LABEL, SINK_LABEL_BYTES);
    memcpy(frame + SINK_LABEL_DATA_HDR + SINK_LABEL_BYTES, V_LABEL, SINK_LABEL_BYTES);

    sink_label_data_t hdr;
    const uint8_t    *data = NULL;
    size_t            data_len = 0;
    CHECK_INT(sink_dec_label_data(frame, sizeof(frame), &hdr, &data, &data_len), 0);
    CHECK_U64(hdr.session, 0x01020304u);
    CHECK_U64(hdr.offset, 0x1122334455667788ull);
    CHECK(data == frame + SINK_LABEL_DATA_HDR);
    CHECK_INT(data_len, 2 * SINK_LABEL_BYTES);
}

static void stream_end_wire(void)
{
    CHECK_ENCODES(sink_enc_stream_end(g_buf, sizeof(g_buf), 5), V_STREAM_END);
    uint32_t session = 0;
    CHECK_INT(sink_dec_stream_end(V_STREAM_END, sizeof(V_STREAM_END), &session), 0);
    CHECK_INT(session, 5);
}

static void coverage_wire(void)
{
    memset(&g_cov, 0, sizeof(g_cov));
    g_cov.count = 1;
    g_cov.regions[0].phys_base   = 0x2c0000000ull;
    g_cov.regions[0].block_count = 1ull << 21;
    CHECK_ENCODES(sink_enc_coverage(g_buf, sizeof(g_buf), &g_cov), V_COVERAGE);

    memset(&g_cov2, 0xff, sizeof(g_cov2));
    CHECK_INT(sink_dec_coverage(V_COVERAGE, sizeof(V_COVERAGE), &g_cov2), 0);
    CHECK_INT(g_cov2.count, 1);
    CHECK_U64(g_cov2.regions[0].phys_base, 0x2c0000000ull);
    CHECK_U64(g_cov2.regions[0].block_count, 1ull << 21);

    /* No runs at all is a valid Coverage. */
    g_cov.count = 0;
    CHECK_INT(sink_enc_coverage(g_buf, sizeof(g_buf), &g_cov), 4);
    CHECK_INT(sink_dec_coverage(g_buf, 4, &g_cov2), 0);
    CHECK_INT(g_cov2.count, 0);
}

static void progress_wire(void)
{
    CHECK_ENCODES(sink_enc_progress(g_buf, sizeof(g_buf), 4, 0x0102030405060708ull), V_PROGRESS);
    uint32_t session = 0;
    uint64_t done = 0;
    CHECK_INT(sink_dec_progress(V_PROGRESS, sizeof(V_PROGRESS), &session, &done), 0);
    CHECK_INT(session, 4);
    CHECK_U64(done, 0x0102030405060708ull);
}

static void challenge_wire(void)
{
    CHECK_ENCODES(sink_enc_challenge(g_buf, sizeof(g_buf), 3, 1ull << 40), V_CHALLENGE);
    sink_challenge_t ch;
    memset(&ch, 0xff, sizeof(ch));
    CHECK_INT(sink_dec_challenge(V_CHALLENGE, sizeof(V_CHALLENGE), &ch), 0);
    CHECK_INT(ch.session, 3);
    CHECK_U64(ch.block_index, 1ull << 40);
}

static void label_wire(void)
{
    CHECK_ENCODES(sink_enc_label(g_buf, sizeof(g_buf), V_LABEL), V_LABEL);
    uint8_t label[SINK_LABEL_BYTES] = { 0 };
    CHECK_INT(sink_dec_label(V_LABEL, sizeof(V_LABEL), label), 0);
    CHECK_MEM(label, V_LABEL, SINK_LABEL_BYTES);
}

static void finish_wire(void)
{
    CHECK_ENCODES(sink_enc_finish(g_buf, sizeof(g_buf), SINK_FINISH_REBOOT, "ok"), V_FINISH);
    uint8_t action = 0xff;
    char    reason[SINK_REASON_MAX];
    CHECK_INT(sink_dec_finish(V_FINISH, sizeof(V_FINISH), &action, reason), 0);
    CHECK_INT(action, SINK_FINISH_REBOOT);
    CHECK_STR(reason, "ok");

    /* No reason is an empty one. */
    CHECK_INT(sink_enc_finish(g_buf, sizeof(g_buf), SINK_FINISH_HALT, NULL), 3);
    CHECK_INT(sink_dec_finish(g_buf, 3, &action, reason), 0);
    CHECK_INT(action, SINK_FINISH_HALT);
    CHECK_STR(reason, "");
}

static void error_wire(void)
{
    CHECK_ENCODES(sink_enc_error(g_buf, sizeof(g_buf), "boom"), V_ERROR);
    char reason[SINK_REASON_MAX];
    CHECK_INT(sink_dec_error(V_ERROR, sizeof(V_ERROR), reason), 0);
    CHECK_STR(reason, "boom");

    CHECK_INT(sink_enc_error(g_buf, sizeof(g_buf), NULL), 2);
    CHECK_INT(sink_dec_error(g_buf, 2, reason), 0);
    CHECK_STR(reason, "");
}

/* The numbers both ends must agree on without ever exchanging them. */
static void wire_constants(void)
{
    CHECK_INT(SINK_MSG_INVENTORY_REQUEST, 0x10);
    CHECK_INT(SINK_MSG_INVENTORY, 0x11);
    CHECK_INT(SINK_MSG_SESSION_INIT, 0x12);
    CHECK_INT(SINK_MSG_INIT_ACK, 0x13);
    CHECK_INT(SINK_MSG_LABEL_DATA, 0x14);
    CHECK_INT(SINK_MSG_STREAM_END, 0x15);
    CHECK_INT(SINK_MSG_COVERAGE, 0x16);
    CHECK_INT(SINK_MSG_CHALLENGE, 0x17);
    CHECK_INT(SINK_MSG_LABEL, 0x18);
    CHECK_INT(SINK_MSG_FINISH, 0x19);
    CHECK_INT(SINK_MSG_ERROR, 0x1a);
    CHECK_INT(SINK_MSG_PROGRESS, 0x1b);

    CHECK_INT(SINK_LABEL_BYTES, 32);
    CHECK_INT(SINK_SEED_BYTES, 32);
    CHECK_INT(SINK_LABEL_DATA_MAX % SINK_LABEL_BYTES, 0);
    CHECK_INT(SINK_MAX_LABEL_BODY, SINK_LABEL_DATA_HDR + SINK_LABEL_DATA_MAX);

    CHECK_INT(SINK_TARGET_RAM, 0);
    CHECK_INT(SINK_TARGET_DISK, 1);
    CHECK_INT(SINK_TARGET_GPU, 6);
    CHECK_INT(SINK_STATUS_ERROR, 0);
    CHECK_INT(SINK_STATUS_OK, 1);
    CHECK_INT(SINK_FINISH_HALT, 0);
    CHECK_INT(SINK_FINISH_EXIT, 1);
    CHECK_INT(SINK_FINISH_REBOOT, 2);
}

/* ── strict decoding ─────────────────────────────────────────────────────── */

/* Every decoder behind one signature, so the checks below run over all of them. */
static int d_inventory_request(const uint8_t *p, size_t n) { uint16_t v; return sink_dec_inventory_request(p, n, &v); }
static int d_inventory(const uint8_t *p, size_t n)         { return sink_dec_inventory(p, n, &g_inv2); }
static int d_session_init(const uint8_t *p, size_t n)      { sink_session_init_t i; return sink_dec_session_init(p, n, &i); }
static int d_init_ack(const uint8_t *p, size_t n)          { sink_init_ack_t a; return sink_dec_init_ack(p, n, &a); }
static int d_stream_end(const uint8_t *p, size_t n)        { uint32_t s; return sink_dec_stream_end(p, n, &s); }
static int d_coverage(const uint8_t *p, size_t n)          { return sink_dec_coverage(p, n, &g_cov2); }
static int d_progress(const uint8_t *p, size_t n)          { uint32_t s; uint64_t d; return sink_dec_progress(p, n, &s, &d); }
static int d_challenge(const uint8_t *p, size_t n)         { sink_challenge_t c; return sink_dec_challenge(p, n, &c); }
static int d_label(const uint8_t *p, size_t n)             { uint8_t l[SINK_LABEL_BYTES]; return sink_dec_label(p, n, l); }
static int d_finish(const uint8_t *p, size_t n)            { uint8_t a; char r[SINK_REASON_MAX]; return sink_dec_finish(p, n, &a, r); }
static int d_error(const uint8_t *p, size_t n)             { char r[SINK_REASON_MAX]; return sink_dec_error(p, n, r); }

static const struct {
    const char    *name;
    int          (*dec)(const uint8_t *, size_t);
    const uint8_t *vec;
    size_t         len;
} DECODERS[] = {
    { "InventoryRequest", d_inventory_request, V_INVENTORY_REQUEST, sizeof(V_INVENTORY_REQUEST) },
    { "Inventory",        d_inventory,         V_INVENTORY,         sizeof(V_INVENTORY) },
    { "SessionInit",      d_session_init,      V_SESSION_INIT,      sizeof(V_SESSION_INIT) },
    { "InitAck",          d_init_ack,          V_INIT_ACK_ERR,      sizeof(V_INIT_ACK_ERR) },
    { "StreamEnd",        d_stream_end,        V_STREAM_END,        sizeof(V_STREAM_END) },
    { "Coverage",         d_coverage,          V_COVERAGE,          sizeof(V_COVERAGE) },
    { "Progress",         d_progress,          V_PROGRESS,          sizeof(V_PROGRESS) },
    { "Challenge",        d_challenge,         V_CHALLENGE,         sizeof(V_CHALLENGE) },
    { "Label",            d_label,             V_LABEL,             sizeof(V_LABEL) },
    { "Finish",           d_finish,            V_FINISH,            sizeof(V_FINISH) },
    { "Error",            d_error,             V_ERROR,             sizeof(V_ERROR) },
};
#define N_DECODERS (sizeof(DECODERS) / sizeof(DECODERS[0]))

/* Decode a copy of exactly n bytes on the heap, so a decoder that reads past
 * the payload is caught by a sanitizer or valgrind, not just by its result. */
static int decode_exact(int (*dec)(const uint8_t *, size_t), const uint8_t *p, size_t n)
{
    uint8_t *copy = malloc(n ? n : 1);
    if (n) memcpy(copy, p, n);
    int rc = dec(copy, n);
    free(copy);
    return rc;
}

static void decoders_refuse_truncation(void)
{
    for (size_t d = 0; d < N_DECODERS; d++) {
        CHECK_INT(decode_exact(DECODERS[d].dec, DECODERS[d].vec, DECODERS[d].len), 0);
        for (size_t n = 0; n < DECODERS[d].len; n++) {
            if (decode_exact(DECODERS[d].dec, DECODERS[d].vec, n) != -1) {
                check_fail(__FILE__, __LINE__, "a truncated payload was accepted");
                fprintf(stderr, "    %s cut to %zu of %zu bytes\n", DECODERS[d].name, n, DECODERS[d].len);
            }
        }
    }
}

static void decoders_refuse_trailing_bytes(void)
{
    for (size_t d = 0; d < N_DECODERS; d++) {
        uint8_t *padded = calloc(1, DECODERS[d].len + 1);
        memcpy(padded, DECODERS[d].vec, DECODERS[d].len);
        if (DECODERS[d].dec(padded, DECODERS[d].len + 1) != -1) {
            check_fail(__FILE__, __LINE__, "a payload with a trailing byte was accepted");
            fprintf(stderr, "    %s\n", DECODERS[d].name);
        }
        free(padded);
    }
}

/* LabelData is the one frame whose length is not fixed by its fields: the
 * header, then between one byte and SINK_LABEL_DATA_MAX of label bytes.
 * (Whether they are whole labels is the session's check, not the codec's.) */
static void label_data_length_limits(void)
{
    static uint8_t frame[SINK_MAX_LABEL_BODY + 1];
    memcpy(frame, V_LABEL_DATA_HEADER, SINK_LABEL_DATA_HDR);
    sink_label_data_t hdr;
    const uint8_t    *data;
    size_t            data_len;

    for (size_t n = 0; n <= SINK_LABEL_DATA_HDR; n++)       /* short header, or no labels */
        CHECK_INT(sink_dec_label_data(frame, n, &hdr, &data, &data_len), -1);

    CHECK_INT(sink_dec_label_data(frame, SINK_LABEL_DATA_HDR + 1, &hdr, &data, &data_len), 0);
    CHECK_INT(data_len, 1);
    CHECK_INT(sink_dec_label_data(frame, SINK_MAX_LABEL_BODY, &hdr, &data, &data_len), 0);
    CHECK_INT(data_len, SINK_LABEL_DATA_MAX);
    CHECK_INT(sink_dec_label_data(frame, SINK_MAX_LABEL_BODY + 1, &hdr, &data, &data_len), -1);
}

/* A string field holds at most max-1 bytes: it must fit its fixed array with
 * the NUL the decoder adds.  [u8 status][u16 len][bytes] is the InitAck. */
static void string_length_limits(void)
{
    char longest[SINK_REASON_MAX], too_long[SINK_REASON_MAX + 1];
    memset(longest, 'x', sizeof(longest) - 1);
    longest[sizeof(longest) - 1] = '\0';
    memset(too_long, 'x', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = '\0';

    int n = sink_enc_init_ack(g_buf, sizeof(g_buf), SINK_STATUS_ERROR, longest);
    CHECK_INT(n, 1 + 2 + SINK_REASON_MAX - 1);
    sink_init_ack_t ack;
    CHECK_INT(sink_dec_init_ack(g_buf, (size_t)n, &ack), 0);
    CHECK_STR(ack.error, longest);

    CHECK_INT(sink_enc_init_ack(g_buf, sizeof(g_buf), SINK_STATUS_ERROR, too_long), -1);
    CHECK_INT(sink_enc_finish(g_buf, sizeof(g_buf), SINK_FINISH_EXIT, too_long), -1);
    CHECK_INT(sink_enc_error(g_buf, sizeof(g_buf), too_long), -1);

    /* The same over-long string, straight off the wire. */
    uint8_t wire[3 + SINK_REASON_MAX];
    wire[0] = SINK_STATUS_ERROR;
    wire[1] = (uint8_t)(SINK_REASON_MAX >> 8);
    wire[2] = (uint8_t)SINK_REASON_MAX;
    memset(wire + 3, 'x', SINK_REASON_MAX);
    CHECK_INT(sink_dec_init_ack(wire, sizeof(wire), &ack), -1);

    /* A length that claims more bytes than the frame holds. */
    const uint8_t lying[] = { 0x00, 0x05, 'b', 'o', 'o', 'm' };
    char reason[SINK_REASON_MAX];
    CHECK_INT(sink_dec_error(lying, sizeof(lying), reason), -1);

    /* Names and nodes: SINK_NAME_MAX-1 fits; a field with no NUL in its
     * array is not encoded at all (rather than read past). */
    sink_session_init_t init = example_session_init();
    memset(init.target, 't', SINK_NAME_MAX - 1);
    init.target[SINK_NAME_MAX - 1] = '\0';
    memset(init.node, 'n', SINK_NODE_MAX - 1);
    init.node[SINK_NODE_MAX - 1] = '\0';
    n = sink_enc_session_init(g_buf, sizeof(g_buf), &init);
    CHECK(n > 0);
    sink_session_init_t out;
    CHECK_INT(sink_dec_session_init(g_buf, (size_t)n, &out), 0);
    CHECK_STR(out.target, init.target);
    CHECK_STR(out.node, init.node);

    init.target[SINK_NAME_MAX - 1] = 't';
    CHECK_INT(sink_enc_session_init(g_buf, sizeof(g_buf), &init), -1);

    /* A SessionInit off the wire whose node is SINK_NODE_MAX bytes long. */
    uint8_t  big[4 + 2 + SINK_NODE_MAX + sizeof(V_SESSION_INIT)];
    uint8_t *w = big;
    memcpy(w, V_SESSION_INIT, 4);                 w += 4;
    *w++ = 0; *w++ = SINK_NODE_MAX;
    memset(w, 'n', SINK_NODE_MAX);                w += SINK_NODE_MAX;
    memcpy(w, V_SESSION_INIT + 10, sizeof(V_SESSION_INIT) - 10);
    w += sizeof(V_SESSION_INIT) - 10;
    CHECK_INT(sink_dec_session_init(big, (size_t)(w - big), &out), -1);
}

static void put_count(uint8_t *p, uint32_t count)
{
    p[0] = (uint8_t)(count >> 24); p[1] = (uint8_t)(count >> 16);
    p[2] = (uint8_t)(count >> 8);  p[3] = (uint8_t)count;
}

/* Counts are bounded by the protocol limits, and the largest message each
 * limit allows still fits a control frame. */
static void count_limits(void)
{
    /* Inventory: SINK_MAX_TARGETS entries, each with the longest strings. */
    memset(&g_inv, 0, sizeof(g_inv));
    g_inv.count = SINK_MAX_TARGETS;
    for (uint32_t i = 0; i < SINK_MAX_TARGETS; i++) {
        sink_target_t *t = &g_inv.targets[i];
        t->kind = SINK_TARGET_DISK;
        memset(t->node, 'n', SINK_NODE_MAX - 1);
        memset(t->name, 'a' + (int)(i % 26), SINK_NAME_MAX - 1);
        t->base = i;
        t->size = ~0ull - i;
        t->sector = 4096;
    }
    int n = sink_enc_inventory(g_buf, SINK_MAX_CTRL_BODY, &g_inv);
    CHECK(n > 0);
    CHECK_INT(sink_dec_inventory(g_buf, (size_t)n, &g_inv2), 0);
    CHECK_INT(g_inv2.count, SINK_MAX_TARGETS);
    CHECK_MEM(&g_inv2.targets[SINK_MAX_TARGETS - 1].name, &g_inv.targets[SINK_MAX_TARGETS - 1].name,
              SINK_NAME_MAX);
    CHECK_U64(g_inv2.targets[SINK_MAX_TARGETS - 1].size, ~0ull - (SINK_MAX_TARGETS - 1));

    g_inv.count = SINK_MAX_TARGETS + 1;
    CHECK_INT(sink_enc_inventory(g_buf, sizeof(g_buf), &g_inv), -1);
    put_count(g_buf, SINK_MAX_TARGETS + 1);
    CHECK_INT(sink_dec_inventory(g_buf, (size_t)n, &g_inv2), -1);

    /* A count larger than the entries that follow. */
    uint8_t one[sizeof(V_INVENTORY)];
    memcpy(one, V_INVENTORY, sizeof(one));
    put_count(one, 3);
    CHECK_INT(sink_dec_inventory(one, sizeof(one), &g_inv2), -1);
    put_count(one, 1);                       /* and one smaller: trailing bytes */
    CHECK_INT(sink_dec_inventory(one, sizeof(one), &g_inv2), -1);
    put_count(one, 0xffffffffu);
    CHECK_INT(sink_dec_inventory(one, sizeof(one), &g_inv2), -1);

    /* Coverage: SINK_MAX_REGIONS runs. */
    memset(&g_cov, 0, sizeof(g_cov));
    g_cov.count = SINK_MAX_REGIONS;
    for (uint32_t i = 0; i < SINK_MAX_REGIONS; i++) {
        g_cov.regions[i].phys_base   = (uint64_t)i << 32;
        g_cov.regions[i].block_count = i + 1;
    }
    n = sink_enc_coverage(g_buf, SINK_MAX_CTRL_BODY, &g_cov);
    CHECK_INT(n, 4 + 16 * SINK_MAX_REGIONS);
    CHECK_INT(sink_dec_coverage(g_buf, (size_t)n, &g_cov2), 0);
    CHECK_INT(g_cov2.count, SINK_MAX_REGIONS);
    CHECK_U64(g_cov2.regions[SINK_MAX_REGIONS - 1].phys_base, (uint64_t)(SINK_MAX_REGIONS - 1) << 32);
    CHECK_U64(g_cov2.regions[SINK_MAX_REGIONS - 1].block_count, SINK_MAX_REGIONS);

    g_cov.count = SINK_MAX_REGIONS + 1;
    CHECK_INT(sink_enc_coverage(g_buf, sizeof(g_buf), &g_cov), -1);
    put_count(g_buf, SINK_MAX_REGIONS + 1);
    CHECK_INT(sink_dec_coverage(g_buf, (size_t)n + 16, &g_cov2), -1);
    put_count(g_buf, 0xffffffffu);
    CHECK_INT(sink_dec_coverage(g_buf, (size_t)n, &g_cov2), -1);
}

/* Every kind the protocol defines decodes, the GPU kinds of version 3
 * included (a source-daemon's inventory carries them), and survives a round
 * trip; an entry of any other kind is refused. */
static void inventory_kinds(void)
{
    uint8_t wire[sizeof(V_INVENTORY)];
    for (unsigned kind = 0; kind < 256; kind++) {
        memcpy(wire, V_INVENTORY, sizeof(wire));
        wire[4] = (uint8_t)kind;
        int rc = sink_dec_inventory(wire, sizeof(wire), &g_inv2);
        if (rc != (kind <= SINK_GPU_RESERVED ? 0 : -1)) {
            check_fail(__FILE__, __LINE__, "wrong result decoding an Inventory entry's kind");
            fprintf(stderr, "    kind %u: got %d\n", kind, rc);
        }
        if (rc == 0)
            CHECK_INT(g_inv2.targets[0].kind, kind);
    }

    /* A GPU's entries as a source-daemon reports them. */
    memset(&g_inv, 0, sizeof(g_inv));
    g_inv.count = 3;
    g_inv.targets[0].kind = SINK_TARGET_GPU;
    strcpy(g_inv.targets[0].name, "gpu0");
    g_inv.targets[0].size = 139ull << 30;
    g_inv.targets[1].kind = SINK_GPU_DECLARED;
    strcpy(g_inv.targets[1].name, "gpu0");
    g_inv.targets[1].size = 141ull << 30;
    g_inv.targets[2].kind = SINK_GPU_RESERVED;
    strcpy(g_inv.targets[2].name, "headroom");
    g_inv.targets[2].size = 512ull << 20;
    int n = sink_enc_inventory(g_buf, sizeof(g_buf), &g_inv);
    CHECK(n > 0);
    CHECK_INT(sink_dec_inventory(g_buf, (size_t)n, &g_inv2), 0);
    CHECK_INT(g_inv2.count, 3);
    for (uint32_t i = 0; i < 3; i++) {
        CHECK_INT(g_inv2.targets[i].kind, g_inv.targets[i].kind);
        CHECK_STR(g_inv2.targets[i].name, g_inv.targets[i].name);
        CHECK_U64(g_inv2.targets[i].size, g_inv.targets[i].size);
    }
}

/* ── encoders and their capacity ─────────────────────────────────────────── */

static int e_inventory_request(uint8_t *b, size_t cap) { return sink_enc_inventory_request(b, cap, 3); }
static int e_inventory(uint8_t *b, size_t cap)         { example_inventory(&g_inv); return sink_enc_inventory(b, cap, &g_inv); }
static int e_session_init(uint8_t *b, size_t cap)      { sink_session_init_t i = example_session_init(); return sink_enc_session_init(b, cap, &i); }
static int e_init_ack(uint8_t *b, size_t cap)          { return sink_enc_init_ack(b, cap, SINK_STATUS_ERROR, "no"); }
static int e_label_data_header(uint8_t *b, size_t cap) { return sink_enc_label_data_header(b, cap, 1, 2); }
static int e_stream_end(uint8_t *b, size_t cap)        { return sink_enc_stream_end(b, cap, 5); }
static int e_coverage(uint8_t *b, size_t cap)          { memset(&g_cov, 0, sizeof(g_cov)); g_cov.count = 2; return sink_enc_coverage(b, cap, &g_cov); }
static int e_progress(uint8_t *b, size_t cap)          { return sink_enc_progress(b, cap, 4, 5); }
static int e_challenge(uint8_t *b, size_t cap)         { return sink_enc_challenge(b, cap, 3, 9); }
static int e_label(uint8_t *b, size_t cap)             { return sink_enc_label(b, cap, V_LABEL); }
static int e_finish(uint8_t *b, size_t cap)            { return sink_enc_finish(b, cap, SINK_FINISH_EXIT, "ok"); }
static int e_error(uint8_t *b, size_t cap)             { return sink_enc_error(b, cap, "boom"); }

static const struct {
    const char *name;
    int       (*enc)(uint8_t *, size_t);
} ENCODERS[] = {
    { "InventoryRequest", e_inventory_request }, { "Inventory", e_inventory },
    { "SessionInit", e_session_init },           { "InitAck", e_init_ack },
    { "LabelData header", e_label_data_header }, { "StreamEnd", e_stream_end },
    { "Coverage", e_coverage },                  { "Progress", e_progress },
    { "Challenge", e_challenge },                { "Label", e_label },
    { "Finish", e_finish },                      { "Error", e_error },
};
#define N_ENCODERS (sizeof(ENCODERS) / sizeof(ENCODERS[0]))

/* With any capacity short of the payload an encoder returns -1 and leaves
 * everything past the capacity alone; with exactly enough it succeeds. */
static void encoders_respect_capacity(void)
{
    for (size_t e = 0; e < N_ENCODERS; e++) {
        int n = ENCODERS[e].enc(g_buf, sizeof(g_buf));
        CHECK(n > 0);
        if (n <= 0)
            continue;
        uint8_t *buf = malloc((size_t)n);
        for (size_t cap = 0; cap < (size_t)n; cap++) {
            memset(buf, 0xee, (size_t)n);
            int rc = ENCODERS[e].enc(buf, cap);
            size_t i = cap;
            while (i < (size_t)n && buf[i] == 0xee) i++;
            if (rc != -1 || i != (size_t)n) {
                check_fail(__FILE__, __LINE__, "encoder ignored its capacity");
                fprintf(stderr, "    %s, capacity %zu of %d: returned %d%s\n", ENCODERS[e].name, cap, n,
                        rc, i != (size_t)n ? ", wrote past the capacity" : "");
            }
        }
        CHECK_INT(ENCODERS[e].enc(buf, (size_t)n), n);
        CHECK_MEM(buf, g_buf, (size_t)n);
        free(buf);
    }
}

/* ── names ───────────────────────────────────────────────────────────────── */

static void kinds_and_actions(void)
{
    /* Only RAM, disk and GPU entries can be a session's target. */
    for (unsigned kind = 0; kind < 256; kind++)
        CHECK_INT(sink_kind_is_target((uint8_t)kind),
                  kind == SINK_TARGET_RAM || kind == SINK_TARGET_DISK || kind == SINK_TARGET_GPU);

    CHECK_STR(sink_kind_name(SINK_TARGET_RAM), "ram");
    CHECK_STR(sink_kind_name(SINK_TARGET_DISK), "disk");
    CHECK_STR(sink_kind_name(SINK_TARGET_GPU), "gpu");
    CHECK_STR(sink_kind_name(SINK_RAM_DECLARED), "declared");
    CHECK_STR(sink_kind_name(SINK_RAM_KERNEL), "kernel");
    CHECK_STR(sink_kind_name(SINK_RAM_RESERVED), "reserved");
    CHECK_STR(sink_kind_name(SINK_RAM_UNUSABLE), "unusable");
    CHECK_STR(sink_kind_name(SINK_GPU_DECLARED), "gpu-hbm");
    CHECK_STR(sink_kind_name(SINK_GPU_RESERVED), "gpu-reserved");
    CHECK_STR(sink_kind_name(200), "kind 200");

    CHECK_STR(sink_finish_action_name(SINK_FINISH_HALT), "halt");
    CHECK_STR(sink_finish_action_name(SINK_FINISH_EXIT), "exit");
    CHECK_STR(sink_finish_action_name(SINK_FINISH_REBOOT), "reboot");
    CHECK_STR(sink_finish_action_name(9), "action 9");
}

int main(void)
{
    RUN(inventory_request_wire);
    RUN(inventory_wire);
    RUN(session_init_wire);
    RUN(init_ack_wire);
    RUN(label_data_wire);
    RUN(stream_end_wire);
    RUN(coverage_wire);
    RUN(progress_wire);
    RUN(challenge_wire);
    RUN(label_wire);
    RUN(finish_wire);
    RUN(error_wire);
    RUN(wire_constants);
    RUN(decoders_refuse_truncation);
    RUN(decoders_refuse_trailing_bytes);
    RUN(label_data_length_limits);
    RUN(string_length_limits);
    RUN(count_limits);
    RUN(inventory_kinds);
    RUN(encoders_respect_capacity);
    RUN(kinds_and_actions);
    return check_result();
}
