/* sshd_story.c - see sshd_story.h */
#include "sshd_story.h"

#include <stddef.h>
#include <string.h>
#include "sshd_flags.h"   /* sshd_stage_same_block: a flag sent under a sibling stage's name is the same flag */

/* The main story in order. Flag numbers are "Story Flag #n" of zeldaret/ss include/d/flag/storyflag_map.h; word / bit = the flag's place in the save's story
 * flag words (0x8e4 of a game file, u16 little endian), computed from that map's US addresses (word = (address - 0x805A9AD8) / 2, the odd byte is the low one).
 * Checked against real saves: a finished game has all 43 steps before Demise, the
 * saves of the Wing Ceremony night have exactly the first two, a new game none. The runtime checks word / bit against the game's own flag index at start.
 * Only flags the game sets once and keeps are here (not, say, #172, which it clears again): a milestone that never comes would stop the count for good. */
typedef struct { uint16_t id; uint8_t word, bit; } StepFlag;
static const struct { const char *name; int n; StepFlag f[3]; } STEPS[SSHD_STORY_MAX_STEP] = {
    {"the Loftwing rescue", 1, {{27, 1, 11}}},
    {"the Wing Ceremony", 1, {{39, 6, 5}}},
    {"the Goddess Sword", 1, {{3, 0, 4}}},
    {"the first morning with Fi", 1, {{36, 2, 4}}},
    {"the way to Faron", 1, {{46, 7, 7}}},
    {"the Sealed Grounds", 1, {{137, 6, 15}}},
    {"Faron Woods", 1, {{87, 10, 9}}},
    {"the Kikwi search", 1, {{57, 2, 12}}},
    {"Ghirahim in Skyview", 1, {{83, 8, 7}}},
    {"Skyview Temple", 1, {{5, 0, 6}}},
    {"the way to Eldin", 1, {{47, 7, 8}}},
    {"Eldin Volcano", 1, {{182, 7, 13}}},
    {"the Earth Temple", 1, {{7, 0, 8}}},
    {"the way to Lanayru", 1, {{48, 7, 9}}},
    {"Lanayru Mine", 1, {{190, 10, 7}}},
    {"the way into the Mining Facility", 1, {{211, 12, 15}}},
    {"Moldarach", 1, {{812, 44, 4}}},
    {"the Goddess's Harp", 1, {{9, 0, 10}}},
    {"the first Imprisoned", 1, {{131, 6, 9}}},
    {"Farore's Courage", 1, {{93, 12, 2}}},
    {"Farore's trial", 1, {{206, 12, 10}}},
    {"the way to the Ancient Cistern", 1, {{155, 4, 9}}},
    {"the Ancient Cistern", 1, {{11, 0, 12}}},
    {"Nayru's Wisdom", 1, {{97, 12, 6}}},
    {"Nayru's trial", 1, {{208, 12, 12}}},
    {"the Sandship", 1, {{15, 1, 0}}},
    {"Din's Power", 1, {{98, 12, 7}}},
    {"Din's trial", 1, {{207, 12, 11}}},
    {"Ghirahim in the Fire Sanctuary", 1, {{84, 8, 8}}},
    {"the Fire Sanctuary", 1, {{13, 0, 14}}},
    {"the second Imprisoned", 1, {{132, 6, 10}}},
    {"raising the Gate of Time", 1, {{340, 19, 10}}},
    {"opening the Gate of Time", 1, {{341, 19, 11}}},
    {"Levias", 1, {{200, 11, 2}}},
    {"the three dragons' songs", 3, {{16, 1, 1}, {170, 5, 9}, {21, 1, 5}}},   /* any order: one step */
    {"the Song of the Hero", 1, {{369, 21, 7}}},
    {"the third Imprisoned", 1, {{133, 6, 11}}},
    {"the last trial gate", 1, {{99, 12, 8}}},
    {"the last trial", 1, {{209, 12, 13}}},
    {"the Stone of Trials", 1, {{22, 1, 6}}},
    {"Sky Keep", 1, {{645, 34, 6}}},
    {"the Horde", 1, {{134, 6, 12}}},
    {"Ghirahim's last fight", 1, {{486, 28, 12}}},
    {"Demise", 1, {{490, 29, 0}}},
};

/* id ranges, inclusive */
typedef struct { uint16_t lo, hi; } Range;
/* One player's own state. Shared, the partner would be thrown about by it: sent to a statue it never used, put into night, left without a sword. */
static const Range PERSONAL[] = {
    {43, 43},      /* first Loftwing jump animation pending (set and cleared around one player's own jump) */
    {58, 58},      /* B-wheel unlocked (set in each game by that player's first wheel item) */
    {86, 86}, {119, 119}, {218, 220}, {752, 752},   /* where I respawn / which pillar I came up through */
    {154, 154}, {657, 659}, {694, 701}, {725, 725}, /* "I am in this room now" marks (Sandship, Sky Keep, the Lumpy Pumpkin beds) */
    {160, 167},    /* my items taken away in the Bokoblin Base */
    {186, 186}, {365, 366}, {471, 471}, {723, 723}, /* what my Scrapper carries / his state */
    {213, 214}, {305, 306}, {399, 399}, {501, 501}, {529, 529}, {684, 684},   /* a minigame in progress */
    {351, 357}, {495, 495}, {522, 523}, {530, 531}, {572, 573}, {703, 705}, {726, 726},   /* Boss Rush / a trial redone: my own replay, it swaps layers */
    {395, 395},    /* Parrow's bottle against MY full pouch */
    {401, 427}, {491, 491},   /* Goddess Walls used up / drawings (cleared when a file starts) */
    {478, 478}, {813, 814}, {849, 849},   /* one-time shop marks (each player buys their own), Beedle's discount */
    {549, 549}, {632, 632}, {653, 653}, {737, 737},   /* night / day, "until I sleep" marks */
    {552, 552}, {555, 555},   /* who got MY copy of Cawlin's letter */
    {675, 675}, {748, 748}, {790, 791}, {796, 796}, {827, 827},   /* set for the length of one scene or errand of mine and cleared by it */
    {565, 571}, {808, 808}, {818, 818}, {832, 832}, {840, 840}, {846, 847},   /* button hints, HUD mode, the open menu tab */
};
/* Side things: shared at once, as before the story steps. */
static const Range SIDE[] = {
    {35, 35}, {42, 42}, {45, 45},                   /* potion lady's bottle, Fun Fun Island explained, fortune teller */
    {150, 150}, {153, 153}, {180, 181}, {185, 185}, {201, 201}, {216, 216},   /* minigame people met / won */
    {227, 256}, {649, 649}, {1087, 1087},           /* Goddess Cubes */
    {278, 286}, {709, 709}, {712, 720},             /* places named on the map */
    {289, 304}, {326, 326}, {329, 329}, {359, 361}, {363, 364}, {371, 374}, {377, 378}, {380, 384}, {386, 394}, {396, 398}, {400, 400},   /* Skyloft side quests */
    {431, 450},                                     /* Goddess Walls revealed */
    {470, 477}, {479, 479}, {482, 482}, {510, 512}, {545, 548}, {550, 551}, {553, 554}, {556, 561}, {574, 581}, {628, 631}, {633, 639}, {641, 644},
    {663, 664}, {667, 667}, {734, 736}, {771, 771}, {825, 825}, {834, 838}, {841, 841}, {1082, 1082}, {1091, 1091}, {1116, 1116}, {1200, 1200},
};
/* World flags the game itself clears when the story moves on (a search ends, a dowsing target is found): for these a clear is progress like a set, so the
 * "never backwards" rule does not judge them by value; the step rule alone decides. (Flags a game sets and clears around ONE player's scene are PERSONAL above;
 * any other flag is only ever lowered by the game that raised it: see sshd_flags.c.) From the flag map's "unset ..." notes. */
static const Range CLEARED_BY_STORY[] = {{55, 55}, {82, 82}, {100, 100}, {169, 169}, {172, 172}, {175, 176}, {643, 643}, {670, 670}, {680, 682}};
static bool in_ranges(const Range *r, size_t n, uint16_t id) {
    for (size_t i = 0; i < n; i++) if (id >= r[i].lo && id <= r[i].hi) return true;
    return false;
}

/* The EvntTag placements of the field and room stages with the scene flag each sets / clears (params1 bits 8..15), read with sshd/tools/stage/list_actors.py
 * from stg_l0. Ids from 192 up (zone flags) are not watched and are left out; dungeon stages (their tags are puzzle cameras: the other player needs
 * those switches) are left out but for D201_1's intro. */
typedef struct { const char *stage; uint8_t id; } EventMark;
static const EventMark MARKS[] = {
    {"D201_1", 83}, {"F000", 131}, {"F002r", 9}, {"F009r", 87}, {"F023", 2}, {"F100", 31}, {"F100_1", 19}, {"F101", 30}, {"F102", 40}, {"F102", 41}, {"F102", 42},
    {"F102", 44}, {"F102", 45}, {"F102", 47}, {"F102_1", 101}, {"F103", 9}, {"F103", 11}, {"F103", 13}, {"F103", 24}, {"F103", 144}, {"F200", 16}, {"F200", 43},
    {"F200", 57}, {"F200", 107}, {"F201_2", 60}, {"F201_2", 61}, {"F201_2", 63}, {"F201_3", 96}, {"F201_3", 116}, {"F202", 21}, {"F202", 34}, {"F202", 36},
    {"F202", 37}, {"F202", 38}, {"F202", 50}, {"F202", 51}, {"F202", 52}, {"F202", 68}, {"F202", 70}, {"F202", 74}, {"F300", 31}, {"F300", 50}, {"F300", 55},
    {"F300", 87}, {"F300_1", 6}, {"F300_1", 9}, {"F300_1", 84}, {"F300_2", 62}, {"F300_2", 63}, {"F300_2", 64}, {"F301_2", 14}, {"F302", 16}, {"F303", 105},
    {"F400", 27},
};
bool sshd_story_event_mark(const char *stage, uint16_t id) {
    if (!stage) return false;
    for (size_t i = 0; i < sizeof MARKS / sizeof MARKS[0]; i++)
        {
        if (MARKS[i].id != id) continue;
        char a[SSHD_STAGE8] = {0}, b[SSHD_STAGE8] = {0};
        strncpy(a, MARKS[i].stage, SSHD_STAGE8 - 1), strncpy(b, stage, SSHD_STAGE8 - 1);
        if (sshd_stage_same_block(a, b)) return true;
    }
    return false;
}

int sshd_story_milestone_step(uint16_t id) {
    for (int s = 0; s < SSHD_STORY_MAX_STEP; s++)
        for (int k = 0; k < STEPS[s].n; k++) if (STEPS[s].f[k].id == id) return s;
    return -1;
}
SshdStoryClass sshd_story_class(uint16_t id) {
    if (sshd_story_milestone_step(id) >= 0) return SSHD_SC_MILESTONE;
    if (in_ranges(PERSONAL, sizeof PERSONAL / sizeof PERSONAL[0], id)) return SSHD_SC_PERSONAL;
    if (in_ranges(SIDE, sizeof SIDE / sizeof SIDE[0], id)) return SSHD_SC_SIDE;
    return SSHD_SC_CHAIN;
}
bool sshd_story_cleared_by_story(uint16_t id) { return in_ranges(CLEARED_BY_STORY, sizeof CLEARED_BY_STORY / sizeof CLEARED_BY_STORY[0], id); }
int sshd_story_step(int (*value)(void *u, uint16_t id), void *u) {
    if (!value) return -1;
    int s = 0;
    for (; s < SSHD_STORY_MAX_STEP; s++)
        for (int k = 0; k < STEPS[s].n; k++) {
            int v = value(u, STEPS[s].f[k].id);
            if (v < 0 && s == 0) return -1;
            if (v <= 0) return s;
        }
    return s;
}
int sshd_story_step_of_slot(const uint8_t *slot) {
    if (!slot) return -1;
    int s = 0;
    for (; s < SSHD_STORY_MAX_STEP; s++)
        for (int k = 0; k < STEPS[s].n; k++) {
            const uint8_t *w = slot + 0x8e4 + 2 * STEPS[s].f[k].word;
            if (!(((unsigned)w[0] | ((unsigned)w[1] << 8)) >> STEPS[s].f[k].bit & 1)) return s;
        }
    return s;
}
const char *sshd_story_step_name(int step) { return step >= 0 && step < SSHD_STORY_MAX_STEP ? STEPS[step].name : ""; }
int sshd_story_step_flags(int step, uint16_t ids[3], uint8_t words[3], uint8_t shifts[3]) {
    if (step < 0 || step >= SSHD_STORY_MAX_STEP) return 0;
    for (int k = 0; k < STEPS[step].n; k++) {
        if (ids) ids[k] = STEPS[step].f[k].id;
        if (words) words[k] = STEPS[step].f[k].word;
        if (shifts) shifts[k] = STEPS[step].f[k].bit;
    }
    return STEPS[step].n;
}
