/* coop_join_save.h - the guest's save at join: "copy the world, keep what is personal" (design: sshd/docs/coop-story-design.md, "The model").
 * The host's wiiking2.sav (any way it got here: save sync, a copied file) is laid over the guest's: for every used game file the WORLD regions
 * (story / dungeon / scene / enemy flags, sshd_save_regions) come from the host, everything else stays the guest's (item flags, chests opened,
 * pouch, name, health, position, settings). A game file the guest does not have yet is taken whole from the host. CRCs are fixed; the guest's old
 * file is kept next to the new one as <guest>.before-join. Pure C + stdio, no game memory. */
#ifndef COOP_JOIN_SAVE_H
#define COOP_JOIN_SAVE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* In memory: both buffers are SSHD_SAVE_SIZE bytes. Returns the number of game files (0..4) that were changed, -1 when either is not a wiiking2.sav. */
int sshd_coop_join_world(uint8_t *guest_file, const uint8_t *host_file, int slots_changed[4]);
/* Files: 0 ok (msg says what was done), 1 nothing to do (the host has no used game file), -1 error (msg says why; the guest file is untouched). */
int sshd_coop_join_save(const char *host_sav, const char *guest_sav, char *msg, size_t cap);
#ifdef __cplusplus
}
#endif
#endif
