// Unit test of runtime/coop/coop_pose.c on its own: a synthetic skeleton (a walk cycle) goes through capture -> encode -> (loss) -> decode -> apply, and the
// result is compared with what was captured; size per message; garbage into the decoder. Built with -DCOOP_POSE_TEST (its own clock).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../runtime/coop/coop_pose.h"

uint64_t coop_pose_test_now_ms;

#define NB 110
#define NPARTS 12
static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t rng = 12345;
static float frand(void) { rng = rng * 1664525u + 1013904223u; return (float)(rng >> 8) / 16777216.0f; }

static void rotmat(float m[12], float ax, float ay, float az) {
    float cx = cosf(ax), sx = sinf(ax), cy = cosf(ay), sy = sinf(ay), cz = cosf(az), sz = sinf(az);
    m[0] = cy * cz, m[1] = -cy * sz, m[2] = sy;
    m[4] = sx * sy * cz + cx * sz, m[5] = -sx * sy * sz + cx * cz, m[6] = -sx * cy;
    m[8] = -cx * sy * cz + sx * sz, m[9] = cx * sy * sz + sx * cz, m[10] = cx * cy;
}

typedef struct { int vertices; int rigid; int count; int tag; int ids[200]; } PartDef;
static PartDef parts[NPARTS];
static float base_rot[NB][3], base_pos[NB][3], amp[NB], freq[NB], kscale[NB][3];  // kscale: the bind-pose scale in the matrix of most of Link's bones
static float view[12];

static void world_bone(int b, float t, float m[12]) {  // a bone in view space, as the game's palette holds it
    float ax = base_rot[b][0] + amp[b] * sinf(t * freq[b]), ay = base_rot[b][1] + amp[b] * 0.7f * sinf(t * freq[b] + 1), az = base_rot[b][2];
    float r[12];
    rotmat(r, ax, ay, az);
    float w[12];  // world: rotation r times the bone's own scale, translation
    memcpy(w, r, sizeof w);
    for (int i = 0; i < 3; i++) for (int c = 0; c < 3; c++) w[i * 4 + c] *= kscale[b][c];
    w[3] = base_pos[b][0] + 10 * sinf(t * freq[b]), w[7] = base_pos[b][1], w[11] = base_pos[b][2] + 8 * cosf(t * freq[b]);
    // to view: V * w (rows)
    float feet[3] = {100.0f + t * 20, 5, -300 + t * 10};
    float tw[3] = {w[3] + feet[0], w[7] + feet[1], w[11] + feet[2]};
    for (int i = 0; i < 3; i++) {
        for (int c = 0; c < 3; c++) m[i * 4 + c] = view[i * 4] * w[0 * 4 + c] + view[i * 4 + 1] * w[1 * 4 + c] + view[i * 4 + 2] * w[2 * 4 + c];
        m[i * 4 + 3] = view[i * 4] * tw[0] + view[i * 4 + 1] * tw[1] + view[i * 4 + 2] * tw[2] + view[i * 4 + 3];
    }
}

static void make_skeleton(void) {
    rotmat(view, 0.3f, 1.1f, 0.0f);
    view[3] = 40, view[7] = -200, view[11] = -900;
    for (int b = 0; b < NB; b++) {
        base_rot[b][0] = (frand() - 0.5f) * 3, base_rot[b][1] = (frand() - 0.5f) * 3, base_rot[b][2] = (frand() - 0.5f) * 3;
        base_pos[b][0] = (frand() - 0.5f) * 60, base_pos[b][1] = frand() * 170, base_pos[b][2] = (frand() - 0.5f) * 40;
        amp[b] = (b % 3 == 0) ? 0 : frand() * 0.6f;  // a third of the bones never move
        freq[b] = 2 + frand() * 6;
        for (int c = 0; c < 3; c++) kscale[b][c] = b % 4 == 0 ? 1.0f : 0.7f + frand() * 0.7f;  // (3 of 4 bones carry a scale)
    }
    for (int p = 0; p < NPARTS; p++) {
        PartDef *d = &parts[p];
        d->rigid = p >= 8;
        d->vertices = d->rigid ? 100 + p : 600 + p * 300;
        d->tag = p * 7;
        d->count = d->rigid ? 1 : 20 + (p * 37) % 140;
        for (int i = 0; i < d->count; i++) d->ids[i] = d->rigid ? (p * 11) % NB : (int)(frand() * NB);
    }
}

static void capture_frame(uint64_t frame, float t, float *keep /* NPARTS * 200 * 12 */) {
    float feet[3] = {100.0f + t * 20, 5, -300 + t * 10};
    for (int p = 0; p < NPARTS; p++) {
        PartDef *d = &parts[p];
        float *m = keep + (size_t)p * 200 * 12;
        for (int i = 0; i < d->count; i++) world_bone(d->ids[i], t, m + i * 12);
        coop_pose_capture(frame, (uint32_t)d->vertices, (uint16_t)d->tag, d->rigid, p == 9 && ((int)(t * 4) & 1), m, (uint32_t)d->count, view, feet, 0.7f * t - 3.0f);
    }
}

int main(void) {
    putenv("LARECOMP_COOP_POSE_KBIT=1000000");  // (the budget governor widens the dead band when over budget: not under test here, accuracy is)
    make_skeleton();
    static float keep[NPARTS * 200 * 12], got[200 * 12];
    static uint8_t msg[COOP_POSE_MAX_BYTES];
    coop_pose_set_world(0x1234);
    // ---- clean channel, then 10 % loss
    for (int pass = 0; pass < 3; pass++) {
        const int loss = pass == 0 ? 0 : pass == 1 ? 10 : 30;
        int shown = 0, ok_msgs = 0, tx = 0;
        double maxrot = 0, maxpos = 0;
        size_t keys_bytes = 0, delta_bytes = 0, nkeys = 0, ndeltas = 0;
        uint64_t t_ms = 1000000;
        for (int f = 0; f < 400; f++) {
            t_ms += 40;
            coop_pose_test_now_ms = t_ms;
            float t = (float)f * 0.04f * (pass == 0 && f > 200 ? 0.0f : 1.0f);  // (the last 200 frames of the clean pass: standing still)
            capture_frame((uint64_t)(2 * f + 1), t, keep);
            capture_frame((uint64_t)(2 * f + 2), t, keep);
            size_t n = coop_pose_take(msg, sizeof msg);
            if (!n) continue;
            tx++;
            if (n && (msg[0] & 15) == 0) delta_bytes += n, ndeltas++; else keys_bytes += n, nkeys++;
            if (loss && (int)(frand() * 100) < loss) continue;
            ok_msgs += coop_pose_receive(msg, n);
            // play exactly the moment of this pose
            coop_pose_test_now_ms = t_ms + COOP_POSE_DELAY_MS;
            if (!coop_pose_have()) continue;
            // (which pose is on show depends on loss: compare with the newest only on the clean channel)
            if (pass == 0) {
                for (int p = 0; p < NPARTS; p++) {
                    PartDef *d = &parts[p];
                    bool hid = false;
                    bool ok = coop_pose_apply((uint64_t)(f * 100 + p), (uint32_t)d->vertices, (uint16_t)d->tag, 0, d->rigid, got, NULL, (uint32_t)d->count, view, &hid);
                    CHECK(ok, "part %d not applied at frame %d", p, f);
                    if (!ok) continue;
                    if (p == 9) CHECK(hid == (((int)(t * 4) & 1) != 0), "hidden flag wrong at frame %d", f);
                    for (int i = 0; i < d->count; i++)
                        for (int k = 0; k < 12; k++) {
                            double e = fabs(got[i * 12 + k] - keep[(size_t)p * 2400 + i * 12 + k]);
                            if (k % 4 == 3) { if (e > maxpos) maxpos = e; } else if (e > maxrot) maxrot = e;
                        }
                }
                shown++;
            }
            coop_pose_test_now_ms = t_ms;
        }
        printf("pass %d (loss %d%%): %d sent, %d decoded; keys %zu avg %zu B, deltas %zu avg %zu B", pass, loss, tx, ok_msgs, nkeys, nkeys ? keys_bytes / nkeys : 0, ndeltas,
               ndeltas ? delta_bytes / ndeltas : 0);
        if (pass == 0) {
            printf("; max rotation error %.5f, max position error %.4f units (%d frames)", maxrot, maxpos, shown);
            CHECK(maxrot < 0.03, "rotation error %.5f", maxrot);
            CHECK(maxpos < 1.2, "position error %.4f", maxpos);
        }
        printf("\n");
        CHECK(ok_msgs > tx * (100 - loss * 2) / 100 - 10, "too few messages decoded: %d of %d", ok_msgs, tx);
    }
    // ---- the partner's head (for the close-up face, which is not sent): the first matrix of their hair, as apply gives it
    {
        float hair[24 * 12], face[44 * 12], out[24 * 12], head[12], feet[3] = {100, 5, -300};
        coop_pose_test_now_ms += 100000;
        for (int i = 0; i < 24; i++) world_bone(i, 1.0f, hair + i * 12);
        for (int i = 0; i < 44; i++) world_bone(40 + i, 1.0f, face + i * 12);
        for (uint64_t f = 8000; f < 8002; f++) {
            coop_pose_capture(f, 2172, 1, false, false, face, 44, view, feet, 0.4f);
            coop_pose_capture(f, 1476, 2, false, false, hair, 24, view, feet, 0.4f);
        }
        const size_t n = coop_pose_test_encode(msg, sizeof msg, true);
        CHECK(n > 0 && coop_pose_receive(msg, n), "the hair pose was not taken");
        coop_pose_test_now_ms += COOP_POSE_DELAY_MS;
        bool hid = true;
        CHECK(coop_pose_partner_head(view, head, &hid) && !hid, "no partner head");
        CHECK(coop_pose_apply(9999, 1476, 2, 0, false, out, NULL, 24, view, NULL), "no hair");
        for (int k = 0; k < 12; k++) CHECK(fabsf(head[k] - out[k]) < 1e-3f, "head %d: %f is not the hair's %f", k, head[k], out[k]);
        for (int k = 3; k < 12; k += 4) CHECK(fabsf(head[k] - hair[k]) < 1.0f, "head is off the hair: %f %f", head[k], hair[k]);
    }
    // ---- a close-up: a piece drawn only now and then, and the draws in another order every time: no keyframe for either
    {
        float a[44 * 12], b[24 * 12], c[30 * 12], out[44 * 12], feet[3] = {100, 5, -300};
        int keys = 0, sent = 0;
        size_t bytes = 0;
        coop_pose_test_now_ms += 100000;
        for (int f = 0; f < 100; f++) {
            coop_pose_test_now_ms += 60;
            for (int i = 0; i < 44; i++) world_bone(i, f * 0.02f, a + i * 12);
            for (int i = 0; i < 24; i++) world_bone(44 + i, f * 0.02f, b + i * 12);
            for (int i = 0; i < 30; i++) world_bone(68 + i, f * 0.02f, c + i * 12);
            const bool there = f % 3 != 2;   // (the third piece: two poses in three)
            for (uint64_t frame = 20000 + 2 * (uint64_t)f; frame < 20002 + 2 * (uint64_t)f; frame++) {
                if (f & 1) coop_pose_capture(frame, 1476, 2, false, false, b, 24, view, feet, 0.4f);
                if (there) coop_pose_capture(frame, 654, 3, false, false, c, 30, view, feet, 0.4f);
                coop_pose_capture(frame, 2172, 1, false, false, a, 44, view, feet, 0.4f);
                if (!(f & 1)) coop_pose_capture(frame, 1476, 2, false, false, b, 24, view, feet, 0.4f);
            }
            const size_t n = coop_pose_take(msg, sizeof msg);
            if (!n) continue;
            CHECK(coop_pose_receive(msg, n), "not taken at %d", f);
            if (f < 10) continue;
            sent++, bytes += n, keys += msg[0] & 1;
            coop_pose_test_now_ms += COOP_POSE_DELAY_MS;
            const bool drawn = coop_pose_apply(30000 + (uint64_t)f, 654, 3, 0, false, out, NULL, 30, view, NULL);
            coop_pose_test_now_ms -= COOP_POSE_DELAY_MS;
            CHECK(drawn == there, "the piece is %s at %d", drawn ? "still drawn" : "missing", f);
        }
        CHECK(sent > 70 && !keys, "close-up: %d keys in %d messages", keys, sent);
        printf("close-up: %d messages, %d keys, %zu B each\n", sent, keys, sent ? bytes / sent : 0);
    }
    // ---- garbage and truncation never crash and are never accepted as a pose they are not
    {
        uint8_t m2[COOP_POSE_MAX_BYTES];
        coop_pose_test_now_ms += 100000;
        capture_frame(9000, 1.0f, keep);
        capture_frame(9001, 1.0f, keep);
        size_t n = coop_pose_test_encode(m2, sizeof m2, true);
        CHECK(n > 0, "no encode");
        int accepted = 0;
        for (int i = 0; i < 20000; i++) {
            uint8_t b[COOP_POSE_MAX_BYTES];
            size_t len = n;
            memcpy(b, m2, n);
            int how = i % 4;
            if (how == 0) len = (size_t)(frand() * (float)n);
            else if (how == 1) for (int k = 0; k < 8; k++) b[(size_t)(frand() * (float)n)] ^= (uint8_t)(1u << (int)(frand() * 8));
            else if (how == 2) for (size_t k = 5; k < len; k++) b[k] = (uint8_t)(frand() * 256);
            else for (size_t k = 0; k < len; k++) b[k] = (uint8_t)(frand() * 256);
            if (how == 3 || how == 2) b[0] = 0xB0 | (uint8_t)(i % 3);
            accepted += coop_pose_receive(b, len);
        }
        printf("garbage: %d of 20000 accepted (bit flips can still be a pose), no crash\n", accepted);
    }
    CoopPoseStats s;
    coop_pose_stats(&s);
    printf("stats: tx %llu msgs %llu bytes, rx %llu, dropped deltas %llu, bad %llu\n", (unsigned long long)s.tx_msgs, (unsigned long long)s.tx_bytes, (unsigned long long)s.rx_msgs,
           (unsigned long long)s.rx_dropped_delta, (unsigned long long)s.rx_bad);
    // The Goddess sword's thin blade (168; the Longsword's 348) has the size of a belt pouch: told apart by where it lies (a measured 168 lies 66 MB from his body)
    CHECK(coop_pose_piece_kind(168, true, 16524) == COOP_KIND_NONE, "the drawn blade is taken for a belt pouch");
    CHECK(coop_pose_piece_kind(348, true, (uint16_t)-9000) == COOP_KIND_NONE, "a blade below his model is taken for a pouch");
    CHECK(coop_pose_piece_kind(168, true, 30) == COOP_KIND_BELT && coop_pose_piece_kind(168, true, (uint16_t)-125) == COOP_KIND_BELT, "a pouch beside his body is not one");
    CHECK(coop_pose_piece_kind(744, true, 16524) == COOP_KIND_HANDS, "another size changes kind by distance");
    CHECK(!coop_pose_apart_from_model(0x7245926000ull), "apart before his model's place is known");
    coop_pose_note_model(0x724189a000ull, 0x72418e4000ull);
    CHECK(coop_pose_apart_from_model(0x7245926000ull) && !coop_pose_apart_from_model(0x72418f0000ull), "the blade / his own memory is judged wrongly");
    printf(g_fail ? "FAILED (%d)\n" : "OK\n", g_fail);
    return g_fail ? 1 : 0;
}
