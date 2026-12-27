/* stream_adapt.h - the video bitrate follows the Wi-Fi link (the rule of the sister Breath of the Wild project's adapt_second). Pure: no sockets, no encoder.
 * The input is the headset's STREAM_OP_STATS, about once a second: frames delivered and frames missed, both counted since it connected. This host resends
 * nothing, so the share of FRAMES missed stands where that project has the share of packets sent again. Over 6 % missed the cap goes down (x0.7, or 1.1 x what is
 * being sent when that is lower, never under the floor); after 5 reports under 2 % it goes up x1.25, never over the configured cap. */
#ifndef STREAM_ADAPT_H
#define STREAM_ADAPT_H

#include <stdint.h>

#define STREAM_ADAPT_FLOOR_KBPS 30000
#define STREAM_ADAPT_MIN_FRAMES 20   /* fewer frames than this in a report (menu pause, nothing sent): no judgement */

typedef struct {
    int cur_kbps;              /* what the encoder is set to; 0: the configured cap */
    int calm;                  /* reports in a row under 2 % */
    int have;                  /* shown / missed below hold the previous report */
    uint32_t shown, missed;
} StreamAdapt;

/* A new session, or the rate set from outside (SET_BITRATE: the new cap): from that rate, counting from the next report. */
static inline void stream_adapt_reset(StreamAdapt *a, int cap_kbps) { a->cur_kbps = cap_kbps, a->calm = 0, a->have = 0, a->shown = a->missed = 0; }

/* One report. actual_kbps: what was sent since the previous one (<= 0: unknown). Returns the rate to set now, 0: no change. */
static inline int stream_adapt_report(StreamAdapt *a, int cap_kbps, int floor_kbps, uint32_t shown, uint32_t missed, int actual_kbps) {
    if (a->cur_kbps <= 0 || a->cur_kbps > cap_kbps) a->cur_kbps = cap_kbps, a->calm = 0;
    uint32_t ds = shown - a->shown, dm = missed - a->missed;
    int had = a->have && shown >= a->shown && missed >= a->missed;   /* (counts that went back: the headset counts anew) */
    a->have = 1, a->shown = shown, a->missed = missed;
    uint64_t total = (uint64_t)ds + dm;
    if (!had || total < STREAM_ADAPT_MIN_FRAMES || floor_kbps >= cap_kbps) return 0;
    int want = a->cur_kbps;
    if ((uint64_t)dm * 100 > total * 6) {
        a->calm = 0;
        int lower = (int)((int64_t)a->cur_kbps * 7 / 10), sent = (int)((int64_t)actual_kbps * 11 / 10);   /* (the cap binds only near the picture's own rate) */
        want = sent > 0 && sent < lower ? sent : lower;
        if (want < floor_kbps) want = floor_kbps;
        if (want > a->cur_kbps) want = a->cur_kbps;
    } else if ((uint64_t)dm * 100 < total * 2) {
        if (++a->calm >= 5 && a->cur_kbps < cap_kbps) {
            want = (int)((int64_t)a->cur_kbps * 5 / 4);
            if (want > cap_kbps) want = cap_kbps;
            a->calm = 2;
        }
    } else a->calm = 0;
    if (want == a->cur_kbps) return 0;
    a->cur_kbps = want;
    return want;
}

#endif
