// Which pieces loaded apart from Link's body are his (runtime/coop/coop_carried.h). A sword of mine that is not taken for mine is missing for both players of co-op.
#include <stdio.h>
#include "coop/coop_carried.h"

static int fails, checks;
#define CHECK(c, m) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, m); } } while (0)

int main(void) {
    static CoopCarried c;
    const float feet[3] = {400, 1100, 6600}, hand[3] = {25, 110, 30}, back[3] = {-10, 120, -25};
    // The Goddess Sword (blade part 168, hilt 1056, scabbard 1140; buffers 40 to 44 KB apart), a player who has not walked a step since it was first drawn
    const uint64_t blade = 0x7245926000ull, hilt = 0x724591c000ull, sheath = 0x7245911000ull;
    CHECK(coop_carried(&c, 1, 1140, sheath, back, feet, NULL), "the scabbard on his back is not his before he walks");
    CHECK(coop_carried(&c, 1, 1056, hilt, hand, feet, NULL), "the hilt in his hand is not his before he walks");
    CHECK(coop_carried(&c, 1, 168, blade, hand, feet, NULL), "the blade beside the hilt is not his before he walks");
    // The blade judged "not his" first (a warp moved him while it was being watched), then its hilt is seen: it is his after all
    memset(&c, 0, sizeof c);
    const float far_feet[3] = {700, 1100, 6600}, off2[3] = {-275, 110, 30};
    CHECK(!coop_carried(&c, 1, 168, blade, hand, feet, NULL), "a lone 168-vertex piece is taken at once");
    CHECK(!coop_carried(&c, 2, 168, blade, off2, far_feet, NULL), "a piece that fell behind is taken");
    CHECK(coop_carried(&c, 3, 1056, hilt, hand, far_feet, NULL), "the hilt is not his");
    CHECK(coop_carried(&c, 3, 168, blade, hand, far_feet, NULL), "the blade stays 'not his' beside its own hilt: it is never drawn for either player");
    // Scenery is still not his: a sword-sized model far to the side, and another model that falls behind as he walks
    memset(&c, 0, sizeof c);
    const float shelf[3] = {220, 80, 10};
    CHECK(!coop_carried(&c, 1, 1056, 0x7300000000ull, shelf, feet, NULL), "a second sword model 220 units out is taken for his");
    float me[3] = {400, 1100, 6600}, off[3] = {40, 50, 40};
    bool his = false;
    for (int f = 0; f < 60; f++) { me[0] += 5, off[0] -= 5; his |= coop_carried(&c, (uint64_t)f + 2, 768, 0x7400000000ull, off, me, NULL); }
    CHECK(!his, "scenery he walks past is taken for his");
    // What goes where he goes is still learned by walking
    memset(&c, 0, sizeof c);
    float me2[3] = {400, 1100, 6600};
    for (int f = 0; f < 60; f++) { me2[0] += 5; his = coop_carried(&c, (uint64_t)f, 759, 0x7500000000ull, hand, me2, NULL); }
    CHECK(his, "a thing carried 300 units is not his");
    printf("test_coop_carried: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
