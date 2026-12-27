// When is the game's camera its own first-person ITEM camera, to which the view is handed over (xr_firstperson.c)?
//
// The old rule was the distance alone: the camera within 60 units of his head. But the third-person camera is pushed that close too, with his back to a wall, in a corner or in
// front of a big door (seen at the Earth Temple's boss door and at Skyview): the view's heading then snapped to the game's camera, comfort turns did nothing and first
// person was not "active" (hands, facing). So the action decides, and the distance is only the further condition (the camera has arrived at his head).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define XR_GAMECAM_NEAR 60.0f   // units from his head

// The actions that have a camera at his head (the player action table, main+0x1638bd8): his aim actions (they all call 0xa8f360, see xr_aim.c) and the ones that sit between
// them in the table with the same kind of flags (items while he hangs or climbs: 0x5a, 0x5b, 0x5d).
static inline bool xr_gamecam_action(uint32_t a) {
    switch (a) {
    case 0x26:                                                    // an item from a vine
    case 0x45: case 0x46:                                         // an item raised / Bow, Slingshot
    case 0x56:                                                    // the look through his eyes without dowsing (not yet seen in play)
    case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e:   // Clawshots and items while he hangs
    case 0x5f:                                                    // Beetle
    case 0x68: case 0x69:                                         // dowsing, Gust Bellows
    case 0x9a: case 0xae:
        return true;
    default:
        return false;
    }
}

// dist2: the squared distance from the game's camera to his head. leap: the Fatal Blow (the eye does not ride his head then, so the distance means nothing).
static inline bool xr_gamecam_item(uint32_t action, float dist2, bool leap) {
    return !leap && dist2 < XR_GAMECAM_NEAR * XR_GAMECAM_NEAR && xr_gamecam_action(action);
}
