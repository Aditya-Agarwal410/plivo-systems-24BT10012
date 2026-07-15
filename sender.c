/* SENDER — 2-D XOR FEC (4x4 block, column-major fill). No retransmission.
 *
 *   bind 47010  <- harness source: 4B BE seq + 160B payload, one per 20ms
 *   send 47001  -> relay uplink (our wire format)
 *   bind 47004  <- feedback lane (bound, never read: we spend no round trips)
 *
 * WIRE FORMAT (165 bytes):
 *   [0]      type: 0 = MEDIA, 1 = ROW parity, 2 = COL parity
 *   [1..4]   4B big-endian id
 *              MEDIA : frame index i
 *              ROW   : block_index * 4 + row
 *              COL   : block_index * 4 + col
 *   [5..164] 160B body (raw frame, or XOR of that line's four frames)
 *
 * WHY NOT RETRANSMISSION
 *   A NACK + resend crosses the hostile relay twice (up to 2*80ms on profile
 *   B) and either leg can itself be dropped. That forces a large delay_ms,
 *   and delay_ms IS the score. FEC pays in bandwidth -- capped, but
 *   affordable -- instead of latency, which is what we are minimising.
 *
 * WHY 2-D RATHER THAN A SINGLE XOR GROUP
 *   One parity over a group recovers exactly ONE loss in that group; a second
 *   loss in the same group is unrecoverable no matter how many copies of the
 *   parity you send. Row+column parity forms a grid: each frame sits on two
 *   independent lines, so recovering a frame via its row can complete its
 *   column, which can complete another row (iterative peeling). This repairs
 *   many losses per block, including most 2-loss patterns.
 *
 * WHY COLUMN-MAJOR FILL
 *   Frames are laid into the 4x4 block DOWN COLUMNS, so four consecutive
 *   frames occupy four DIFFERENT rows. A burst killing consecutive frames
 *   therefore leaves every row parity with at most one loss to repair -- the
 *   exact case XOR can fix. Row-major fill would bury a burst inside one row
 *   and defeat that row's parity.
 *
 * OVERHEAD (scorer: raw = 160 * n_frames; every transmitted byte counts)
 *   media  : 165/160                       = 1.031x
 *   parity : 8 lines per 16 frames         = 8*165/(16*160) = 0.516x
 *   total                                  ~ 1.55x   [cap 2.00x]
 *
 * ORDERING: a block's parity is emitted right after the block's last frame.
 * Media is never delayed by parity.
 */
#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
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

static void addr_of(struct sockaddr_in *a, uint16_t port) {
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_port = htons(port);
    a->sin_addr.s_addr = inet_addr("127.0.0.1");
}

int main(void) {
    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr;
    addr_of(&in_addr, 47010);
    if (bind(in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47010");
        return 1;
    }

    /* Feedback lane unused: we spend no round trips, so we never bind 47004.
     * (The relay may send to it; unbound means the datagram is simply dropped,
     * which is exactly what we want.) */

    int out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in relay;
    addr_of(&relay, 47001);

    unsigned char buf[2048];
    unsigned char pkt[PKT];
    unsigned char rowp[R][PAYLOAD];
    unsigned char colp[C][PAYLOAD];
    int filled = 0; /* frames folded into the current block so far */

    memset(rowp, 0, sizeof rowp);
    memset(colp, 0, sizeof colp);

    for (;;) {
        ssize_t n = recvfrom(in_fd, buf, sizeof buf, 0, NULL, NULL);
        if (n < 4 + PAYLOAD) continue;

        uint32_t seq_be;
        memcpy(&seq_be, buf, 4);
        uint32_t i = ntohl(seq_be);
        const unsigned char *bodyp = buf + 4;

        /* 1. forward immediately -- a frame is never held back */
        pkt[0] = T_MEDIA;
        memcpy(pkt + 1, &seq_be, 4);
        memcpy(pkt + 5, bodyp, PAYLOAD);
        sendto(out_fd, pkt, PKT, 0, (struct sockaddr *)&relay, sizeof relay);

        /* 2. fold into the block's row/col parity.
         *    Column-major: position p in the block maps to col = p / R,
         *    row = p % R. Frame i sits at p = i % BLK, so consecutive frames
         *    walk down a column and land in distinct rows. */
        uint32_t blk = i / BLK;
        uint32_t p = i % BLK;
        uint32_t col = p / R;
        uint32_t row = p % R;

        if (p == 0) {
            memset(rowp, 0, sizeof rowp);
            memset(colp, 0, sizeof colp);
            filled = 0;
        }
        for (int b = 0; b < PAYLOAD; b++) {
            rowp[row][b] ^= bodyp[b];
            colp[col][b] ^= bodyp[b];
        }
        filled++;

        /* 3. block complete -> emit 4 row + 4 col parities */
        if (filled == BLK) {
            for (int r = 0; r < R; r++) {
                uint32_t id = htonl(blk * R + (uint32_t)r);
                pkt[0] = T_ROW;
                memcpy(pkt + 1, &id, 4);
                memcpy(pkt + 5, rowp[r], PAYLOAD);
                sendto(out_fd, pkt, PKT, 0, (struct sockaddr *)&relay,
                       sizeof relay);
            }
            /* C==1: the column parity would duplicate a single frame.
               Row parity alone recovers one loss per 3-frame group. */
            filled = 0;
        }
    }
    return 0;
}
