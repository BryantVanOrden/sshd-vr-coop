// Render-thread research probe (rt_probe.c, LARECOMP_RT_PROBE=1).
#pragma once
#include <stdint.h>

extern int g_rtp;  // -1 not asked yet, 0 off, 1 on
void rtp_init(void);
enum { RTP_CBUF, RTP_INDEX, RTP_VERTEX, RTP_CMD, RTP_KINDS };
enum { RTP_BEGIN_REC = 1, RTP_END_REC, RTP_FIRST_DRAW, RTP_SUBMIT, RTP_SUBMIT_END, RTP_SYNC_WAIT, RTP_QFENCE, RTP_QFINISH, RTP_PRESENT, RTP_PRESENT_END,
       RTP_ACQUIRE, RTP_ADD_MEM, RTP_CMD_FENCE, RTP_COUNTER, RTP_MARK };
void rtp_ev_(uint32_t kind, uint64_t a, uint64_t b);
void rtp_bind_ubuf_(int stage, uint64_t first, uint64_t n, const void *ranges);
void rtp_bind_vbuf_(uint64_t first, uint64_t n, const void *ranges);
void rtp_rec_draw_(const void *rec, int indexed, uint32_t itype, uint64_t iaddr, uint64_t count);
void rtp_exec_draw_(const void *rec);
void rtp_read_(int kind, uint64_t addr, uint64_t size);
void rtp_exec_(int begin, uint64_t n);
void rtp_sync_(uint64_t ns, uint64_t sync);
void rtp_present_(int begin);

static inline int rtp_on(void) {
    if (__builtin_expect(g_rtp < 0, 0)) rtp_init();
    return g_rtp;
}
#define rtp_ev(k, a, b) do { if (rtp_on()) rtp_ev_(k, a, b); } while (0)
#define rtp_read(k, a, s) do { if (rtp_on()) rtp_read_(k, a, s); } while (0)
