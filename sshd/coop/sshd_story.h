/* sshd_story.h - the main story of Skyward Sword HD as ordered STEPS, for the co-op flag rules (sshd_flags.c). Pure C, no game memory.
 * Spec: sshd/docs/coop-story-design.md, "Story steps". Why: story flags used to be shared the moment one player set them, while each player still plays each
 * scene on their own. A player who was handed the flags of a scene they had not reached lost that scene's follow-up and looped (the Wing Ceremony).
 *
 * A STEP is one part of the main story that ends with a flag the game sets once and never clears (a "milestone": Wing Ceremony completed, a dungeon beaten,
 * a trial done ...). A player's step = how many milestones, counted from the start with none left out, are set in their game. The count never looks past a
 * missing milestone, so one flag that is set too early (an edited save, a wrong note in the flag map) cannot put a player ahead.
 * The three dragons' songs can be done in any order: they are ONE step, complete when all three flags are set.
 *
 * Every story flag has a class:
 *   MILESTONE  ends a step. Never taken from the partner: a game gets it by playing the scene, or by "Join <partner> here" (a world reload).
 *   CHAIN      everything not listed (the default): taken from the partner only when my step is PAST the step the partner was in when it set the flag.
 *   SIDE       side quests, Goddess Cubes, map names: shared at once, as before.
 *   PERSONAL   one player's own state (where I respawn, night / day, a minigame in progress, items taken away in the Bokoblin Base, button hints): never sent,
 *              never accepted.
 * The tables are compiled in (the headsets do not have the data folder: without this all four rule files are missing there). */
#ifndef SSHD_STORY_H
#define SSHD_STORY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { SSHD_SC_CHAIN = 0, SSHD_SC_MILESTONE, SSHD_SC_SIDE, SSHD_SC_PERSONAL } SshdStoryClass;

#define SSHD_STORY_MAX_STEP 44        /* the number of steps = the step of a finished game (fits the 7 bits of the FLAGS header) */
#define SSHD_STORY_IDS 1280           /* story flag ids are below this (the game has 1202) */

SshdStoryClass sshd_story_class(uint16_t id);
bool sshd_story_cleared_by_story(uint16_t id);   /* a world flag the game clears as the story moves on: its clear is progress, not a step back */
int sshd_story_milestone_step(uint16_t id);   /* the step this flag ends (0 = the first), -1 = not a milestone */
/* A scene flag that a cutscene trigger of a stage (EVENT_TAG, "EvntTag") sets or clears when its scene has played: the tag only starts the scene while it reads
 * the other way. Taken from a partner who is not past me in the story it would switch MY copy of the scene off, and with it the story flags only my own scene
 * sets (the area intros that end a step, #182 Eldin and #190 Lanayru Mine among them): held by the router like a chain flag. */
bool sshd_story_event_mark(const char *stage, uint16_t id);
/* My step from a reader of my own story flags (value < 0 = not readable). -1 when the first milestone is not readable. */
int sshd_story_step(int (*value)(void *u, uint16_t id), void *u);
/* The step of one game file of a save (slot = SSHD_SAVE_SLOT_DATA bytes; the committed story flags at 0x8e4, positions from the flag map's addresses). */
int sshd_story_step_of_slot(const uint8_t *slot);
/* What the step that comes AFTER `step` milestones is about, for a notice: step 1 -> "the Wing Ceremony". "" past the end. */
const char *sshd_story_step_name(int step);
/* The flags of one step (for tests and the runtime's self-check against the game's own flag index): returns how many (1..3), 0 past the end. */
int sshd_story_step_flags(int step, uint16_t ids[3], uint8_t words[3], uint8_t shifts[3]);

#ifdef __cplusplus
}
#endif
#endif
