/* RECEIVER — immediate forward + 2-D XOR peeling. No round trips.
 *
 *   bind 47002  <- media/parity from our sender, via the hostile relay
 *   send 47020  -> harness player: 4B BE seq + 160B payload (fixed format)
 *   send 47003  -> feedback lane (bound, unused by design)
 *
 * THE THREE DECISIONS
 *
 * 1. FORWARD ON ARRIVAL, NO JITTER BUFFER.
 *    The player timestamps the FIRST arrival of each seq and compares it to
 *    t0 + DELAY_MS + i*20ms. It does not care about pacing or order. Holding
 *    a frame can only make it later, never earlier -- so a jitter buffer here
 *    is pure downside. Shipping instantly is what lets delay_ms sit just
 *    above the relay's own transit time rather than transit + buffer.
 *
 * 2. RECOVER BY 2-D PEELING.
 *    Each frame lies on one row line and one column line. Any line missing
 *    exactly one member is repaired by XOR-ing the line's parity with its
 *    surviving members. A repair can complete a crossing line, so we sweep
 *    until no further progress -- this is what fixes multi-loss blocks that
 *    a single XOR group cannot.
 *
 * 3. NEVER BLOCK.
 *    select() with a short timeout drives the loop, so a quiet socket never
 *    parks us while a deadline passes.
 *
 * DUPLICATES are free: `sent` is a per-seq latch, and the player counts only
 * the first arrival anyway.
 */
#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define PAYLOAD 160
#define PKT 165
#define R 1
#define C 3
#define BLK (R * C)

#define T_MEDIA 0
#define T_ROW 1
#define T_COL 2

/* Ring of blocks. 512 blocks * 16 frames * 20ms = 163 s of history: a slot is
 * long dead before it is reused, so no aliasing within a run. */
#define NBLK 512
#define BIDX(b) ((b) & (NBLK - 1))

static unsigned char body[NBLK][BLK][PAYLOAD];
static unsigned char have[NBLK][BLK];
static unsigned char sent[NBLK][BLK];
static unsigned char rowp[NBLK][R][PAYLOAD];
static unsigned char rowp_have[NBLK][R];
static unsigned char colp[NBLK][C][PAYLOAD];
static unsigned char colp_have[NBLK][C];

/* Which block currently owns each ring slot. A run of DURATION_S=30 uses only
 * ~94 blocks so the ring never wraps in practice, but a long run would reuse
 * a slot and inherit the previous block's have/sent flags -- which would emit
 * stale payloads and score as corrupt. touch() makes reuse explicit and safe
 * rather than relying on the run being short. */
static uint32_t owner[NBLK];
static unsigned char owned[NBLK];

/* Reset a ring slot the first time a new block lands in it. */
static void touch(uint32_t blk) {
    uint32_t bi = BIDX(blk);
    if (owned[bi] && owner[bi] == blk) return;
    memset(have[bi], 0, sizeof have[bi]);
    memset(sent[bi], 0, sizeof sent[bi]);
    memset(rowp_have[bi], 0, sizeof rowp_have[bi]);
    memset(colp_have[bi], 0, sizeof colp_have[bi]);
    owner[bi] = blk;
    owned[bi] = 1;
}

static int out_fd;
static struct sockaddr_in player;

static void addr_of(struct sockaddr_in *a, uint16_t port) {
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_port = htons(port);
    a->sin_addr.s_addr = inet_addr("127.0.0.1");
}

/* column-major: block position p -> col = p / R, row = p % R */
static inline uint32_t pos_of(uint32_t row, uint32_t col) { return col * R + row; }

/* Emit frame (blk,p) to the player exactly once. */
static void emit(uint32_t blk, uint32_t p) {
    uint32_t bi = BIDX(blk);
    if (sent[bi][p] || !have[bi][p]) return;
    unsigned char out[4 + PAYLOAD];
    uint32_t seq = blk * BLK + p;
    uint32_t be = htonl(seq);
    memcpy(out, &be, 4);
    memcpy(out + 4, body[bi][p], PAYLOAD);
    sendto(out_fd, out, sizeof out, 0, (struct sockaddr *)&player,
           sizeof player);
    sent[bi][p] = 1;
}

/* One peeling pass over a block. Returns 1 if anything was recovered. */
static int peel_once(uint32_t blk) {
    uint32_t bi = BIDX(blk);
    int progress = 0;

    for (int r = 0; r < R; r++) {
        if (!rowp_have[bi][r]) continue;
        int miss = -1, nmiss = 0;
        for (int c = 0; c < C; c++) {
            uint32_t p = pos_of((uint32_t)r, (uint32_t)c);
            if (!have[bi][p]) { miss = c; nmiss++; }
        }
        if (nmiss == 1) {
            uint32_t mp = pos_of((uint32_t)r, (uint32_t)miss);
            memcpy(body[bi][mp], rowp[bi][r], PAYLOAD);
            for (int c = 0; c < C; c++) {
                if (c == miss) continue;
                uint32_t p = pos_of((uint32_t)r, (uint32_t)c);
                for (int b = 0; b < PAYLOAD; b++)
                    body[bi][mp][b] ^= body[bi][p][b];
            }
            have[bi][mp] = 1;
            emit(blk, mp);
            progress = 1;
        }
    }

    for (int c = 0; c < C; c++) {
        if (!colp_have[bi][c]) continue;
        int miss = -1, nmiss = 0;
        for (int r = 0; r < R; r++) {
            uint32_t p = pos_of((uint32_t)r, (uint32_t)c);
            if (!have[bi][p]) { miss = r; nmiss++; }
        }
        if (nmiss == 1) {
            uint32_t mp = pos_of((uint32_t)miss, (uint32_t)c);
            memcpy(body[bi][mp], colp[bi][c], PAYLOAD);
            for (int r = 0; r < R; r++) {
                if (r == miss) continue;
                uint32_t p = pos_of((uint32_t)r, (uint32_t)c);
                for (int b = 0; b < PAYLOAD; b++)
                    body[bi][mp][b] ^= body[bi][p][b];
            }
            have[bi][mp] = 1;
            emit(blk, mp);
            progress = 1;
        }
    }
    return progress;
}

/* Sweep until fixpoint: a row repair can unlock a column repair, and so on. */
static void peel(uint32_t blk) {
    for (int it = 0; it < R + C; it++)
        if (!peel_once(blk)) break;
}

int main(void) {
    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr;
    addr_of(&in_addr, 47002);
    if (bind(in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47002");
        return 1;
    }

    out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    addr_of(&player, 47020);

    /* No feedback socket: 47003 is the RELAY's listening port, not ours.
     * We never send feedback, so we never touch it. */

    memset(have, 0, sizeof have);
    memset(sent, 0, sizeof sent);
    memset(rowp_have, 0, sizeof rowp_have);
    memset(colp_have, 0, sizeof colp_have);
    memset(owned, 0, sizeof owned);

    unsigned char buf[2048];

    for (;;) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(in_fd, &rf);
        struct timeval tv = {0, 2000}; /* 2 ms: never park on a quiet socket */
        int r = select(in_fd + 1, &rf, NULL, NULL, &tv);
        if (r <= 0 || !FD_ISSET(in_fd, &rf)) continue;

        ssize_t n = recvfrom(in_fd, buf, sizeof buf, 0, NULL, NULL);
        if (n < PKT) continue;

        uint8_t type = buf[0];
        uint32_t be;
        memcpy(&be, buf + 1, 4);
        uint32_t id = ntohl(be);

        if (type == T_MEDIA) {
            uint32_t blk = id / BLK, p = id % BLK, bi = BIDX(blk);
            touch(blk);
            if (!have[bi][p]) {
                memcpy(body[bi][p], buf + 5, PAYLOAD);
                have[bi][p] = 1;
            }
            emit(blk, p);   /* forward at once; latch makes dups free */
            peel(blk);      /* a late frame can complete a line */
        } else if (type == T_ROW) {
            uint32_t blk = id / R, r_ = id % R, bi = BIDX(blk);
            touch(blk);
            if (!rowp_have[bi][r_]) {
                memcpy(rowp[bi][r_], buf + 5, PAYLOAD);
                rowp_have[bi][r_] = 1;
            }
            peel(blk);
        } else if (type == T_COL) {
            uint32_t blk = id / C, c_ = id % C, bi = BIDX(blk);
            touch(blk);
            if (!colp_have[bi][c_]) {
                memcpy(colp[bi][c_], buf + 5, PAYLOAD);
                colp_have[bi][c_] = 1;
            }
            peel(blk);
        }
    }
    return 0;
}
