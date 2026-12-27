// runtime/coop/coop_near.c: when the partner is too close to be drawn.
#include "../../runtime/coop/coop_near.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static CoopNearIn at(float eye_to_them, float feet_apart) {
    CoopNearIn in = {.first_person = true, .eye = {0, 150, 0}, .me = {0, 0, 0}, .them = {eye_to_them, 0, 0}};
    in.me[0] = eye_to_them - feet_apart;
    return in;
}

int main(void) {
    CoopNearIn in = at(100, 100);
    assert(!coop_near_rule(false, &in));                  // arm's length: a high five is drawn
    in = at(61, 61); assert(!coop_near_rule(false, &in));
    in = at(59, 59); assert(coop_near_rule(false, &in));
    in = at(70, 70); assert(coop_near_rule(true, &in) && !coop_near_rule(false, &in));   // hysteresis
    in = at(81, 81); assert(!coop_near_rule(true, &in));
    // walking in and out: one change each way
    bool h = false; int changes = 0;
    for (int d = 120; d >= 0; d--) { in = at((float)d, (float)d); const bool n = coop_near_rule(h, &in); changes += n != h, h = n; }
    for (int d = 0; d <= 120; d++) { in = at((float)d, (float)d); const bool n = coop_near_rule(h, &in); changes += n != h, h = n; }
    assert(changes == 2 && !h);
    // another height (a floor above, below): drawn
    in = at(10, 10); in.them[1] = 300; in.me[1] = 0; assert(!coop_near_rule(false, &in));
    in = at(10, 10); in.them[1] = -300; assert(!coop_near_rule(false, &in));
    // third person / cutscene camera: never hidden
    in = at(0, 0); in.first_person = false; assert(!coop_near_rule(true, &in));
    // a story scene, both on one spot, my head leaning a metre away: hidden until the scene ends or they are apart
    in = at(100, 10); in.in_event = true; assert(coop_near_rule(false, &in) && coop_near_rule(true, &in));
    in.in_event = false; assert(!coop_near_rule(true, &in));
    in = at(100, 90); in.in_event = true; assert(!coop_near_rule(true, &in));
    // the stored state times out when the partner is no longer drawn
    in = at(0, 0);
    assert(coop_near_update(&in, 1000) && coop_near_hidden(1400) && !coop_near_hidden(1600));
    // a shared scene hides the partner in any view, and only while it is being said
    in = at(100, 10); in.first_person = false;
    coop_near_scene(true, 5000); assert(coop_near_update(&in, 5100));
    in = at(100, 200); in.first_person = false;
    coop_near_scene(false, 5200); assert(!coop_near_update(&in, 5300));
    coop_near_scene(true, 6000); assert(!coop_near_update(&in, 7000));
    // after a scene it stays hidden until the two are apart, then comes back and stays
    in = at(100, 10); in.first_person = false;
    coop_near_scene(true, 8000); assert(coop_near_update(&in, 8100));
    coop_near_scene(false, 8200); assert(coop_near_update(&in, 8300));
    in = at(100, 200); in.first_person = false; assert(!coop_near_update(&in, 8400));
    in = at(100, 10); in.first_person = false; assert(!coop_near_update(&in, 8500));
    // beside: right of the way they face, the same way while they turn, anew after a jump, nothing when off
    {
        CoopBeside b = {0};
        float f[3] = {100, 0, 100}, o[2];
        coop_beside(&b, 110, f, 0, o); assert(fabsf(o[0] + 110) < 0.01f && fabsf(o[1]) < 0.01f);
        coop_beside(&b, 110, f, 1.5707963f, o); assert(fabsf(o[0] + 110) < 0.01f);
        f[0] = 900; coop_beside(&b, 110, f, 1.5707963f, o); assert(fabsf(o[0]) < 0.01f && fabsf(o[1] - 110) < 0.01f);
        coop_beside(&b, -110, f, 0, o); assert(fabsf(o[1] + 110) < 0.01f);
        coop_beside(&b, 0, f, 0, o); assert(o[0] == 0 && o[1] == 0 && !b.have);
    }
    puts("test_coop_near: ok");
    return 0;
}
