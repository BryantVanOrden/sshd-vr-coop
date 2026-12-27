// Which save folder a launch without test switches should use. Headsets set up with LARECOMP_SAVE_DIR=save_play in sshd.env have the
// player's progress there while a normal launch reads "save": the start screen asks once (runtime/ui/launcher.mm) and keeps the answer (setting save_dir).
// Nothing here writes, moves or deletes anything.
#ifndef SSHD_SAVE_PICK_H
#define SSHD_SAVE_PICK_H
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
// true: <base>/save_play holds a save (a question is due). *play_time / *save_time: when each folder's game file was last written (0: none).
bool save_pick_offer(const char *base, long long *play_time, long long *save_time);
// The setting's value as a folder name: "save_play", else "save" (anything else in the ini is not followed).
const char *save_pick_dir(const char *setting);
#ifdef __cplusplus
}
#endif
#endif
