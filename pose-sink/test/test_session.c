/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Amodo Design Ltd */

/*
 * The sink side of the protocol's session rules (sink_session.c), from
 * sink_proto.h: which SessionInits are accepted and why the others are not,
 * the strictly sequential LabelData stream, StreamEnd and its Coverage, and
 * Challenges, including the label placement contract (label idx of a session
 * is the 32 bytes at base + idx * 32 of its target).
 *
 * Runs unprivileged on any machine.  The session code is given a made-up
 * inventory, and the two things it would touch are stood in for:
 *   - RAM: this file defines sink_inventory_map_ram / _unmap_ram (the only
 *     functions sink_session.c takes from sink_inventory.c, which is not
 *     linked), handing out ordinary memory for the inventory's "physical"
 *     ranges, so a test can look at what a session stored and where.
 *   - disk: a file in the working directory, which a session opens O_DIRECT
 *     just as it would a block device.  The disk cases are skipped where the
 *     filesystem refuses O_DIRECT.
 *
 * Grew out of test/sink-sessions.sh, which drove the same cases through a
 * running sink-daemon and needed root, a RAM carve-out and scsi_debug.
 */

#include "sink_session.h"
#include "sink_inventory.h"
#include "check.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

/* ── fake physical RAM ───────────────────────────────────────────────────── */

#define FILL  0xEE                 /* what memory and disk hold before any label */
#define GUARD 65536                /* either side of a region, to catch a stray write */

typedef struct {
    uint64_t base, size;           /* the "physical" range in the inventory */
    uint8_t *mem;                  /* GUARD + size + GUARD bytes */
} fake_ram_t;

/* Two regions, as a machine with two carve-outs reports them. */
static fake_ram_t g_ram[] = {
    { 0x100000000ull, 4u << 20, NULL },
    { 0x200000000ull, 2u << 20, NULL },
};
#define RAM_A (g_ram[0].base)
#define RAM_B (g_ram[1].base)
#define N_RAM (sizeof(g_ram) / sizeof(g_ram[0]))

static int g_live_maps;            /* mapped and not yet unmapped */
static int g_stray_maps;           /* requests outside every region: a session bug */
static int g_map_fails;            /* make the next mapping fail, as /dev/mem can */

/* The memory behind a "physical" address. */
static uint8_t *phys(uint64_t addr)
{
    for (size_t i = 0; i < N_RAM; i++)
        if (addr >= g_ram[i].base && addr - g_ram[i].base <= g_ram[i].size)
            return g_ram[i].mem + GUARD + (addr - g_ram[i].base);
    return NULL;
}

void *sink_inventory_map_ram(uint64_t phys_start, uint64_t size)
{
    if (g_map_fails)
        return NULL;
    for (size_t i = 0; i < N_RAM; i++) {
        if (phys_start >= g_ram[i].base && size <= g_ram[i].size &&
            phys_start - g_ram[i].base <= g_ram[i].size - size) {
            g_live_maps++;
            return phys(phys_start);
        }
    }
    g_stray_maps++;
    return NULL;
}

void sink_inventory_unmap_ram(void *p, uint64_t size)
{
    (void)size;
    if (p)
        g_live_maps--;
}

/* ── the inventory the sessions are checked against ──────────────────────── */

#define DISK_SIZE   (8u << 20)
#define DISK_SECTOR 4096
#define NO_DISK     "/nonexistent/pose-sink-test"

static sink_inventory_t g_inv;
static char             g_disk[SINK_NAME_MAX] = "";
static int              g_have_disk;
static uint64_t         g_page;
static uint8_t         *g_tx;      /* aligned, as the daemon's receive buffer is */
static char             g_why[SINK_REASON_MAX];

static void add(uint8_t kind, const char *node, const char *name, uint64_t base, uint64_t size,
                uint32_t sector)
{
    sink_target_t *t = &g_inv.targets[g_inv.count++];
    memset(t, 0, sizeof(*t));
    t->kind = kind;
    snprintf(t->node, sizeof(t->node), "%s", node);
    snprintf(t->name, sizeof(t->name), "%s", name);
    t->base   = base;
    t->size   = size;
    t->sector = sector;
}

static void remove_disk(void)
{
    if (g_disk[0])
        unlink(g_disk);
}

/* An 8 MiB file to be the disk, if this filesystem takes O_DIRECT. */
static void make_disk(void)
{
    snprintf(g_disk, sizeof(g_disk), "pose-sink-test-disk-XXXXXX");
    int fd = mkstemp(g_disk);
    if (fd < 0) {
        perror("mkstemp");
        g_disk[0] = '\0';
        return;
    }
    atexit(remove_disk);
    close(fd);
    fd = open(g_disk, O_RDWR | O_DIRECT);
    if (fd < 0) {
        fprintf(stderr, "SKIP disk cases: O_DIRECT on %s: %s\n", g_disk, strerror(errno));
        return;
    }
    close(fd);
    g_have_disk = 1;
}

static void fill_disk(void)
{
    if (!g_have_disk)
        return;
    static uint8_t block[1 << 20];
    memset(block, FILL, sizeof(block));
    int fd = open(g_disk, O_WRONLY | O_TRUNC);
    for (unsigned i = 0; fd >= 0 && i < DISK_SIZE / sizeof(block); i++)
        if (write(fd, block, sizeof(block)) != (ssize_t)sizeof(block))
            break;
    if (fd < 0 || fsync(fd) != 0 || close(fd) != 0) {
        perror("fill_disk");
        exit(2);
    }
}

static void setup(void)
{
    g_page = (uint64_t)sysconf(_SC_PAGE_SIZE);
    g_tx   = aligned_alloc(64, SINK_LABEL_DATA_MAX + 64);
    for (size_t i = 0; i < N_RAM; i++) {
        g_ram[i].mem = mmap(NULL, g_ram[i].size + 2 * GUARD, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (g_ram[i].mem == MAP_FAILED || !g_tx) {
            perror("setup");
            exit(2);
        }
    }
    make_disk();

    /* Targets among the map entries and the other things an inventory holds
     * that are not this machine's targets. */
    add(SINK_RAM_DECLARED, "", "dram", RAM_A, 16u << 20, 0);
    add(SINK_TARGET_RAM, "", "ram", g_ram[0].base, g_ram[0].size, 0);
    add(SINK_RAM_KERNEL, "", "System RAM", RAM_A + (8u << 20), 8u << 20, 0);
    add(SINK_TARGET_RAM, "", "ram", g_ram[1].base, g_ram[1].size, 0);
    add(SINK_TARGET_GPU, "", "gpu0", 0, 1u << 30, 0);
    add(SINK_TARGET_RAM, "dpu0", "far", 0x300000000ull, 4u << 20, 0);
    add(SINK_TARGET_DISK, "", NO_DISK, 0, DISK_SIZE, 512);
    if (g_have_disk)
        add(SINK_TARGET_DISK, "", g_disk, 0, DISK_SIZE, DISK_SECTOR);
}

/* Every case starts with no sessions, untouched memory and an untouched disk. */
static void fresh(void)
{
    sink_session_close_all();
    for (size_t i = 0; i < N_RAM; i++)
        memset(g_ram[i].mem, FILL, g_ram[i].size + 2 * GUARD);
    g_map_fails = 0;
    g_why[0] = '\0';
}

/* ── helpers ─────────────────────────────────────────────────────────────── */

static sink_session_init_t mk(uint32_t session, const char *target, uint64_t base, uint64_t size,
                              uint32_t chunk_blocks)
{
    sink_session_init_t init;
    memset(&init, 0, sizeof(init));
    init.session = session;
    snprintf(init.target, sizeof(init.target), "%s", target);
    init.base         = base;
    init.size         = size;
    init.chunk_blocks = chunk_blocks;
    return init;
}

#define ACCEPTED(init_expr) do { \
    sink_session_init_t i_ = (init_expr); \
    sink_init_ack_t a_; \
    int before_ = sink_session_count(); \
    memset(&a_, 0xff, sizeof(a_)); \
    CHECK_INT(sink_session_init(&g_inv, &i_, &a_), 1); \
    CHECK_INT(a_.status, SINK_STATUS_OK); \
    CHECK_STR(a_.error, ""); \
    CHECK_INT(sink_session_count(), before_ + 1); \
    } while (0)

/* A rejection says why in the InitAck and holds nothing. */
#define REJECTED(init_expr, why) do { \
    sink_session_init_t i_ = (init_expr); \
    sink_init_ack_t a_; \
    int before_ = sink_session_count(), maps_ = g_live_maps; \
    memset(&a_, 0xff, sizeof(a_)); \
    CHECK_INT(sink_session_init(&g_inv, &i_, &a_), 0); \
    CHECK_INT(a_.status, SINK_STATUS_ERROR); \
    CHECK_STR(a_.error, (why)); \
    CHECK_INT(sink_session_count(), before_); \
    CHECK_INT(g_live_maps, maps_); \
    } while (0)

/* A protocol error: -1 and the reason the daemon sends in its Error frame. */
#define VIOLATION(call, why) do { \
    g_why[0] = '\0'; \
    CHECK_INT((call), -1); \
    CHECK_STR(g_why, (why)); \
    } while (0)

/* The label bytes a test stream carries at byte offset off of session
 * `session`: any part of a stream can be regenerated on its own. */
static void labels(uint8_t *out, uint32_t session, uint64_t off, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint64_t at = off + i, x = (at / 8 + 1) * 0x9E3779B97F4A7C15ull + session;
        x ^= x >> 29; x *= 0xBF58476D1CE4E5B9ull; x ^= x >> 32;
        out[i] = (uint8_t)(x >> (8 * (at % 8)));
    }
}

static int data(uint32_t session, uint64_t offset, size_t len)
{
    sink_label_data_t hdr = { session, offset };
    labels(g_tx, session, offset, len);
    return sink_session_label_data(&hdr, g_tx, len, g_why, sizeof(g_why));
}

/* Send [0, size) in frames of `frame` bytes. */
static void stream(uint32_t session, uint64_t size, size_t frame)
{
    for (uint64_t off = 0; off < size; off += frame) {
        size_t n = size - off < frame ? (size_t)(size - off) : frame;
        if (data(session, off, n) != 0) {
            check_fail(__FILE__, __LINE__, "a frame of a valid stream was refused");
            fprintf(stderr, "    session %u offset %llu: %s\n", session, (unsigned long long)off, g_why);
            return;
        }
    }
}

static sink_coverage_t g_cov;

/* StreamEnd, and the one-run Coverage the placement contract calls for. */
static void end_stream(uint32_t session, uint64_t base, uint64_t size)
{
    memset(&g_cov, 0xff, sizeof(g_cov));
    CHECK_INT(sink_session_stream_end(session, &g_cov, g_why, sizeof(g_why)), 0);
    CHECK_INT(g_cov.count, 1);
    CHECK_U64(g_cov.regions[0].phys_base, base);
    CHECK_U64(g_cov.regions[0].block_count, size / SINK_LABEL_BYTES);
}

/* A Challenge that must be answered with the stream's label at that block. */
static void challenge_matches(uint32_t session, uint64_t block)
{
    uint8_t got[SINK_LABEL_BYTES], want[SINK_LABEL_BYTES];
    memset(got, 0x55, sizeof(got));
    labels(want, session, block * SINK_LABEL_BYTES, SINK_LABEL_BYTES);
    if (sink_session_challenge(session, block, got, g_why, sizeof(g_why)) != 0 ||
        memcmp(got, want, SINK_LABEL_BYTES) != 0) {
        check_fail(__FILE__, __LINE__, "challenge did not return the stored label");
        fprintf(stderr, "    session %u block %llu\n", session, (unsigned long long)block);
    }
}

/* A Challenge that cannot be answered: zeros and a reason for the log, so the
 * verifier sees a mismatch and the run carries on. */
#define CHALLENGE_ZEROS(session, block, why) do { \
    uint8_t l_[SINK_LABEL_BYTES]; \
    memset(l_, 0x55, sizeof(l_)); \
    VIOLATION(sink_session_challenge((session), (block), l_, g_why, sizeof(g_why)), (why)); \
    CHECK_FILL(l_, 0x00, SINK_LABEL_BYTES); \
    } while (0)

/* ── SessionInit ─────────────────────────────────────────────────────────── */

static void init_rejections(void)
{
    fresh();
    char multiples[64];
    snprintf(multiples, sizeof(multiples), "base and size must be multiples of %llu bytes",
             (unsigned long long)g_page);

    sink_session_init_t init = mk(0, "ram", RAM_A, g_page, 1);
    strcpy(init.node, "dpu0");
    REJECTED(init, "no such node 'dpu0'");

    REJECTED(mk(SINK_MAX_SESSIONS, "ram", RAM_A, g_page, 1), "session number 32 is out of range");
    REJECTED(mk(0xffffffffu, "ram", RAM_A, g_page, 1), "session number 4294967295 is out of range");
    REJECTED(mk(0, "ram", RAM_A, 0, 1), "size is zero");
    REJECTED(mk(0, "ram", RAM_A, g_page, 0), "chunk_blocks is zero");
    REJECTED(mk(0, "ram", RAM_A, g_page, 1000),
             "size is not a whole number of super-chunks (chunk_blocks * 32 bytes)");
    REJECTED(mk(0, "ram", RAM_A, g_page + 16, 1),
             "size is not a whole number of super-chunks (chunk_blocks * 32 bytes)");

    /* The target must be one of this machine's own targets, by name. */
    REJECTED(mk(0, "nope", RAM_A, g_page, 1), "no such target 'nope'");
    REJECTED(mk(0, "dram", RAM_A, g_page, 1), "no such target 'dram'");              /* a RAM map entry */
    REJECTED(mk(0, "System RAM", RAM_A + (8u << 20), g_page, 1), "no such target 'System RAM'");
    REJECTED(mk(0, "far", 0x300000000ull, g_page, 1), "no such target 'far'");       /* a downstream sink's */
    REJECTED(mk(0, "gpu0", 0, g_page, 1),
             "GPU target 'gpu0' is labelled by the source-daemon, not a sink session");

    /* [base, base + size) must lie inside one inventory entry. */
    REJECTED(mk(0, "ram", RAM_A - g_page, g_page, 1), "range lies outside target 'ram'");
    REJECTED(mk(0, "ram", RAM_A + g_ram[0].size, g_page, 1), "range lies outside target 'ram'");
    REJECTED(mk(0, "ram", RAM_A + g_page, g_ram[0].size, 1), "range lies outside target 'ram'");
    REJECTED(mk(0, "ram", RAM_A, g_ram[0].size + g_page, 1), "range lies outside target 'ram'");
    REJECTED(mk(0, "ram", RAM_A + g_ram[0].size - g_page, RAM_B - RAM_A, 1),         /* spans two entries */
             "range lies outside target 'ram'");
    REJECTED(mk(0, "ram", ~0ull - g_page + 1, 2 * g_page, 1), "range lies outside target 'ram'");
    REJECTED(mk(0, "ram", RAM_A, ~0ull - 31, 1), "range lies outside target 'ram'"); /* base + size wraps */

    /* RAM is mapped by page, a disk written by sector. */
    REJECTED(mk(0, "ram", RAM_A + 32, g_page, 1), multiples);
    REJECTED(mk(0, "ram", RAM_A, g_page / 2, 1), multiples);
    REJECTED(mk(0, NO_DISK, 100, 1u << 20, 1), "base and size must be multiples of 512 bytes");
    REJECTED(mk(0, NO_DISK, 0, 512 + 256, 1), "base and size must be multiples of 512 bytes");

    /* The target itself refusing. */
    g_map_fails = 1;
    REJECTED(mk(0, "ram", RAM_A, g_page, 1), "cannot map the RAM range through /dev/mem");
    g_map_fails = 0;
    REJECTED(mk(0, NO_DISK, 0, 1u << 20, 1), "cannot open the disk O_DIRECT: No such file or directory");

    /* None of that held anything: the same session number is still free. */
    CHECK_INT(sink_session_count(), 0);
    CHECK_INT(g_stray_maps, 0);
    ACCEPTED(mk(0, "ram", RAM_A, g_page, 1));
}

static void init_accepts_non_overlapping_ranges(void)
{
    fresh();
    const uint64_t quarter = g_ram[0].size / 4;

    ACCEPTED(mk(0, "ram", RAM_A, quarter, 1024));
    ACCEPTED(mk(1, "ram", RAM_A + quarter, quarter, 1));                 /* adjacent is not overlapping */
    REJECTED(mk(2, "ram", RAM_A + quarter / 2, quarter, 1), "range overlaps session 0");
    ACCEPTED(mk(3, "ram", RAM_A + 2 * quarter, quarter, 1));
    REJECTED(mk(1, "ram", RAM_A + 3 * quarter, quarter, 1), "session 1 is already initialised");
    REJECTED(mk(5, "ram", RAM_A + 3 * quarter - g_page, 2 * g_page, 1), "range overlaps session 3");
    REJECTED(mk(5, "ram", RAM_A, g_ram[0].size, 1), "range overlaps session 0");   /* contains them all */
    REJECTED(mk(5, "ram", RAM_A + quarter + g_page, g_page, 1), "range overlaps session 1"); /* inside one */

    /* Session numbers are the verifier's: any order, gaps allowed.  RAM
     * regions share the name "ram"; the range picks the entry. */
    ACCEPTED(mk(31, "ram", RAM_B, g_ram[1].size, 1));
    ACCEPTED(mk(7, "ram", RAM_A + 3 * quarter, quarter, 1));
    CHECK_INT(sink_session_count(), 5);
    CHECK_INT(g_live_maps, 5);
    CHECK_INT(g_stray_maps, 0);
}

static void init_fills_every_slot(void)
{
    fresh();
    for (uint32_t i = 0; i < SINK_MAX_SESSIONS; i++)
        ACCEPTED(mk(i, "ram", RAM_A + i * g_page, g_page, 1));
    CHECK_INT(sink_session_count(), SINK_MAX_SESSIONS);
    REJECTED(mk(SINK_MAX_SESSIONS, "ram", RAM_B, g_page, 1), "session number 32 is out of range");
    REJECTED(mk(0, "ram", RAM_B, g_page, 1), "session 0 is already initialised");
}

/* ── LabelData, StreamEnd, Coverage ──────────────────────────────────────── */

/* Frames of any size, as long as each starts where the last one ended, land
 * at base + offset and nowhere else. */
static void stream_stores_labels_at_base_plus_offset(void)
{
    fresh();
    const uint64_t base = RAM_A + (1u << 20), size = 2u << 20;
    static uint8_t want[2u << 20];
    labels(want, 4, 0, sizeof(want));

    ACCEPTED(mk(4, "ram", base, size, 1024));
    CHECK_INT(data(4, 0, SINK_LABEL_BYTES), 0);                          /* one label */
    CHECK_INT(data(4, SINK_LABEL_BYTES, 4096), 0);
    CHECK_INT(data(4, SINK_LABEL_BYTES + 4096, SINK_LABEL_DATA_MAX), 0); /* the largest frame */
    uint64_t at = SINK_LABEL_BYTES + 4096 + SINK_LABEL_DATA_MAX;
    CHECK_INT(data(4, at, (size_t)(size - at)), 0);

    CHECK_MEM(phys(base), want, size);
    CHECK_FILL(phys(RAM_A) - GUARD, FILL, GUARD + (1u << 20));           /* nothing before the range */
    CHECK_FILL(phys(base + size), FILL, (1u << 20) + GUARD);             /* nothing after it */

    end_stream(4, base, size);
}

/* Sessions are separate streams, each with its own offset. */
static void streams_do_not_share_a_cursor(void)
{
    fresh();
    const uint64_t size = 4 * g_page;
    static uint8_t want[4 * 65536];
    ACCEPTED(mk(0, "ram", RAM_A, size, 1));
    ACCEPTED(mk(1, "ram", RAM_B, size, 1));

    CHECK_INT(data(0, 0, g_page), 0);
    CHECK_INT(data(1, 0, 2 * g_page), 0);
    CHECK_INT(data(0, g_page, 3 * g_page), 0);
    CHECK_INT(data(1, 2 * g_page, 2 * g_page), 0);

    labels(want, 0, 0, size);
    CHECK_MEM(phys(RAM_A), want, size);
    labels(want, 1, 0, size);
    CHECK_MEM(phys(RAM_B), want, size);
    end_stream(1, RAM_B, size);
    end_stream(0, RAM_A, size);
}

/* Each of these ends the connection in the daemon.  None of them stores
 * anything or moves the stream on. */
static void label_data_violations(void)
{
    fresh();
    const uint64_t size = 4 * g_page;
    char why[SINK_REASON_MAX];

    VIOLATION(data(0, 0, 4096), "LabelData for session 0, which is not initialised");
    ACCEPTED(mk(0, "ram", RAM_A, size, 1));
    VIOLATION(data(3, 0, 4096), "LabelData for session 3, which is not initialised");
    VIOLATION(data(SINK_MAX_SESSIONS, 0, 4096), "LabelData for session 32, which is not initialised");
    VIOLATION(data(0xffffffffu, 0, 4096), "LabelData for session 4294967295, which is not initialised");

    /* The sink never seeks: not ahead, not back. */
    VIOLATION(data(0, 4096, 4096), "LabelData for session 0 at offset 4096, expected 0");
    CHECK_INT(data(0, 0, g_page), 0);
    snprintf(why, sizeof(why), "LabelData for session 0 at offset 0, expected %llu",
             (unsigned long long)g_page);
    VIOLATION(data(0, 0, g_page), why);
    snprintf(why, sizeof(why), "LabelData for session 0 at offset %llu, expected %llu",
             (unsigned long long)(g_page + 32), (unsigned long long)g_page);
    VIOLATION(data(0, g_page + 32, 32), why);

    VIOLATION(data(0, g_page, 48), "LabelData of 48 bytes is not a whole number of labels");
    snprintf(why, sizeof(why), "LabelData for session 0 runs %llu bytes past its end",
             (unsigned long long)g_page);
    VIOLATION(data(0, g_page, 4 * g_page), why);

    /* A RAM target takes aligned stores only (Device memory on arm64), so a
     * payload that is not from the daemon's aligned receive buffer is refused
     * rather than copied. */
    sink_label_data_t hdr = { 0, g_page };
    VIOLATION(sink_session_label_data(&hdr, g_tx + 4, 32, g_why, sizeof(g_why)),
              "internal: LabelData payload is not aligned (receive buffer not from sink_net_alloc_rx)");

    /* Only the one good frame was stored, and the stream carries on from it. */
    static uint8_t want[4 * 65536];
    labels(want, 0, 0, size);
    CHECK_MEM(phys(RAM_A), want, g_page);
    CHECK_FILL(phys(RAM_A + g_page), FILL, 3 * g_page);
    CHECK_INT(data(0, g_page, 3 * g_page), 0);
    CHECK_MEM(phys(RAM_A), want, size);
    end_stream(0, RAM_A, size);
}

static void stream_end_violations(void)
{
    fresh();
    const uint64_t size = 2 * g_page;
    char why[SINK_REASON_MAX];

    VIOLATION(sink_session_stream_end(0, &g_cov, g_why, sizeof(g_why)),
              "StreamEnd for session 0, which is not initialised");
    VIOLATION(sink_session_stream_end(SINK_MAX_SESSIONS, &g_cov, g_why, sizeof(g_why)),
              "StreamEnd for session 32, which is not initialised");
    ACCEPTED(mk(0, "ram", RAM_A, size, 1));
    VIOLATION(sink_session_stream_end(3, &g_cov, g_why, sizeof(g_why)),
              "StreamEnd for session 3, which is not initialised");

    /* Coverage is only ever reported for a range that holds all its labels. */
    snprintf(why, sizeof(why), "StreamEnd for session 0 after 0 of %llu bytes", (unsigned long long)size);
    VIOLATION(sink_session_stream_end(0, &g_cov, g_why, sizeof(g_why)), why);
    CHECK_INT(data(0, 0, g_page), 0);
    snprintf(why, sizeof(why), "StreamEnd for session 0 after %llu of %llu bytes",
             (unsigned long long)g_page, (unsigned long long)size);
    VIOLATION(sink_session_stream_end(0, &g_cov, g_why, sizeof(g_why)), why);

    CHECK_INT(data(0, g_page, g_page), 0);
    end_stream(0, RAM_A, size);
    VIOLATION(sink_session_stream_end(0, &g_cov, g_why, sizeof(g_why)),
              "StreamEnd for session 0, which already ended");
    VIOLATION(data(0, size, 32), "LabelData for session 0 after its StreamEnd");
    VIOLATION(data(0, 0, 32), "LabelData for session 0 after its StreamEnd");
}

/* ── Challenge ───────────────────────────────────────────────────────────── */

static void challenge_returns_the_label_at_base_plus_index(void)
{
    fresh();
    const uint64_t size = 2 * g_page, blocks = size / SINK_LABEL_BYTES;
    ACCEPTED(mk(2, "ram", RAM_A + g_page, size, 64));
    ACCEPTED(mk(9, "ram", RAM_B, size, 64));
    stream(2, size, 4096);
    stream(9, size, 4096);
    end_stream(2, RAM_A + g_page, size);
    end_stream(9, RAM_B, size);

    for (uint64_t b = 0; b < blocks; b++) {
        challenge_matches(2, b);
        challenge_matches(9, b);
    }

    /* The answer is read from the target when asked, not kept by the sink:
     * what is in the proven memory now is what the verifier gets. */
    uint8_t got[SINK_LABEL_BYTES];
    memset(phys(RAM_B + 5 * SINK_LABEL_BYTES), 0x77, SINK_LABEL_BYTES);
    CHECK_INT(sink_session_challenge(9, 5, got, g_why, sizeof(g_why)), 0);
    CHECK_FILL(got, 0x77, SINK_LABEL_BYTES);
    challenge_matches(9, 4);
    challenge_matches(9, 6);
}

static void unanswerable_challenges_get_zeros(void)
{
    fresh();
    const uint64_t size = g_page, blocks = size / SINK_LABEL_BYTES;
    char why[SINK_REASON_MAX];

    CHALLENGE_ZEROS(0, 0, "Challenge for session 0, which is not initialised");
    CHALLENGE_ZEROS(SINK_MAX_SESSIONS, 0, "Challenge for session 32, which is not initialised");
    CHALLENGE_ZEROS(0xffffffffu, 0, "Challenge for session 4294967295, which is not initialised");

    ACCEPTED(mk(0, "ram", RAM_A, size, 1));
    CHALLENGE_ZEROS(0, 0, "Challenge for session 0 before its labels are stored");
    stream(0, size, 4096);
    CHALLENGE_ZEROS(0, 0, "Challenge for session 0 before its labels are stored");   /* no StreamEnd yet */
    end_stream(0, RAM_A, size);

    challenge_matches(0, blocks - 1);
    snprintf(why, sizeof(why), "Challenge for session 0 block %llu, past its %llu blocks",
             (unsigned long long)blocks, (unsigned long long)blocks);
    CHALLENGE_ZEROS(0, blocks, why);
    snprintf(why, sizeof(why), "Challenge for session 0 block 18446744073709551615, past its %llu blocks",
             (unsigned long long)blocks);
    CHALLENGE_ZEROS(0, ~0ull, why);
    snprintf(why, sizeof(why), "Challenge for session 0 block 576460752303423488, past its %llu blocks",
             (unsigned long long)blocks);
    CHALLENGE_ZEROS(0, 1ull << 59, why);        /* index * 32 would wrap to 0 */

    /* Not a protocol error: the session still answers. */
    challenge_matches(0, 0);
}

/* ── disk ────────────────────────────────────────────────────────────────── */

static void read_disk(uint8_t *out)
{
    int fd = open(g_disk, O_RDONLY);
    size_t got = 0;
    while (fd >= 0 && got < DISK_SIZE) {
        ssize_t n = read(fd, out + got, DISK_SIZE - got);
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    if (fd >= 0)
        close(fd);
    CHECK_INT(got, DISK_SIZE);
}

/* A disk session: frames smaller than a sector and not a divisor of the
 * staging block, a range that does not start at byte 0 and is longer than
 * one staging block, and challenges read back from the device. */
static void disk_session(void)
{
    if (!g_have_disk)
        return;
    fresh();
    fill_disk();
    const uint64_t base = 1u << 20, size = 5u << 20;
    static uint8_t on_disk[DISK_SIZE], want[5u << 20];
    char why[SINK_REASON_MAX];

    REJECTED(mk(0, g_disk, 100, 1u << 20, 1), "base and size must be multiples of 4096 bytes");
    snprintf(why, sizeof(why), "range lies outside target '%s'", g_disk);
    REJECTED(mk(0, g_disk, 0, DISK_SIZE + DISK_SECTOR, 1), why);
    ACCEPTED(mk(0, g_disk, base, size, 4));
    REJECTED(mk(1, g_disk, base + size - DISK_SECTOR, 1u << 20, 4), "range overlaps session 0");
    ACCEPTED(mk(1, g_disk, base + size, 1u << 20, 4));                   /* a second session on the disk */
    ACCEPTED(mk(2, "ram", RAM_A, g_page, 1));                            /* RAM ranges are a different space */

    stream(0, size, 160);
    CHALLENGE_ZEROS(0, 0, "Challenge for session 0 before its labels are stored");
    end_stream(0, base, size);

    labels(want, 0, 0, size);
    read_disk(on_disk);
    CHECK_FILL(on_disk, FILL, base);
    CHECK_MEM(on_disk + base, want, size);
    CHECK_FILL(on_disk + base + size, FILL, DISK_SIZE - base - size);    /* session 1 not streamed yet */

    stream(1, 1u << 20, SINK_LABEL_DATA_MAX);
    end_stream(1, base + size, 1u << 20);
    labels(want, 1, 0, 1u << 20);
    read_disk(on_disk);
    CHECK_MEM(on_disk + base + size, want, 1u << 20);
    CHECK_FILL(on_disk + base + size + (1u << 20), FILL, DISK_SIZE - base - size - (1u << 20));

    const uint64_t blocks = size / SINK_LABEL_BYTES;
    const uint64_t at[] = { 0, 1, 127, 128, 129, blocks / 2, blocks - 129, blocks - 1 };
    for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++)
        challenge_matches(0, at[i]);
    challenge_matches(1, 0);
    challenge_matches(1, (1u << 20) / SINK_LABEL_BYTES - 1);

    snprintf(why, sizeof(why), "Challenge for session 0 block %llu, past its %llu blocks",
             (unsigned long long)blocks, (unsigned long long)blocks);
    CHALLENGE_ZEROS(0, blocks, why);            /* not session 1's first label, which lies there */
}

/* ── the end ─────────────────────────────────────────────────────────────── */

static void close_all_releases_everything(void)
{
    fresh();
    ACCEPTED(mk(0, "ram", RAM_A, g_page, 1));
    ACCEPTED(mk(1, "ram", RAM_B, g_page, 1));
    stream(0, g_page, 4096);
    end_stream(0, RAM_A, g_page);
    CHECK_INT(g_live_maps, 2);

    sink_session_close_all();
    CHECK_INT(sink_session_count(), 0);
    CHECK_INT(g_live_maps, 0);
    CHALLENGE_ZEROS(0, 0, "Challenge for session 0, which is not initialised");
    VIOLATION(data(1, 0, 32), "LabelData for session 1, which is not initialised");

    /* Labels stay where they were put: only the sessions are gone. */
    static uint8_t want[65536];
    labels(want, 0, 0, g_page);
    CHECK_MEM(phys(RAM_A), want, g_page);

    ACCEPTED(mk(0, "ram", RAM_A, g_page, 1));
    sink_session_close_all();
    CHECK_INT(g_live_maps, 0);
    CHECK_INT(g_stray_maps, 0);
}

int main(void)
{
    setup();
    RUN(init_rejections);
    RUN(init_accepts_non_overlapping_ranges);
    RUN(init_fills_every_slot);
    RUN(stream_stores_labels_at_base_plus_offset);
    RUN(streams_do_not_share_a_cursor);
    RUN(label_data_violations);
    RUN(stream_end_violations);
    RUN(challenge_returns_the_label_at_base_plus_index);
    RUN(unanswerable_challenges_get_zeros);
    RUN(disk_session);
    RUN(close_all_releases_everything);
    return check_result();
}
