/* sshd_save.h - reader / editor for SSHD's wiiking2.sav (layout: sshd/docs/save-format.md). Pure C, no I/O: works on a buffer.
 * One file holds ALL game files: 3 player files + the autosave (slot index 3), each with its own CRC-32 that covers the slot AND its record. */
#ifndef SSHD_SAVE_H
#define SSHD_SAVE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SSHD_SAVE_SIZE        0x1DE20u
#define SSHD_SAVE_SLOTS       4          /* indices 0..2 = game files 1..3, 3 = the autosave */
#define SSHD_SAVE_AUTOSAVE    3
#define SSHD_SAVE_HDR         0x20u
#define SSHD_SAVE_SLOT_STRIDE 0x53C0u
#define SSHD_SAVE_SLOT_DATA   0x53BCu    /* bytes of game data; the u32 CRC follows */
#define SSHD_SAVE_REC_OFF     0x1D9B0u
#define SSHD_SAVE_REC_SIZE    0x118u
#define SSHD_SAVE_CRC_GAP     0x2238u    /* zero bytes between slot data and record inside the CRC message */
#define SSHD_TICKS_PER_SEC    19200000u  /* play time unit (19.2 MHz) */

typedef struct {
    int used;                  /* the file exists (the game's new_file flag is clear) */
    int checksum_ok;           /* stored CRC == computed CRC */
    uint64_t play_ticks;       /* 19.2 MHz ticks; play_ticks / SSHD_TICKS_PER_SEC = seconds */
    uint64_t saved_unix;       /* time of the last save, Unix seconds (observed) */
    uint32_t stored_crc, calc_crc;
    uint16_t counter;          /* record +0x10: "appears to be a counter" (always 0 in observed saves) */
    uint8_t uuid[16];          /* record +0x00 */
    int uuid_copy_ok;          /* record +0x54 equals +0x00 */
} SshdSaveSlot;

typedef struct {
    uint32_t version;          /* header u32 at 0x1C: 43 = v1.0.0, 44 = v1.0.1 */
    SshdSaveSlot slot[SSHD_SAVE_SLOTS];
} SshdSave;

uint32_t sshd_crc32(const void *data, size_t n, uint32_t prev);   /* zlib CRC-32; pass 0 first */
uint32_t sshd_save_slot_crc(const uint8_t *file, int slot);        /* the checksum the game would store (file must be SSHD_SAVE_SIZE bytes) */
int  sshd_save_parse(const uint8_t *file, size_t n, SshdSave *out);   /* 0 ok; -1 not a wiiking2.sav (size, "PROJ" magic) */
/* Replace slot `slot` of dst by slot `slot` of src (data + record), then fix that slot's CRC. Other slots are untouched. 0 ok, -1 bad args. */
int  sshd_save_copy_slot(uint8_t *dst, const uint8_t *src, int slot);
void sshd_save_fix_crc(uint8_t *file, int slot);                   /* recompute and store one slot's CRC */

#ifdef __cplusplus
}
#endif
#endif
