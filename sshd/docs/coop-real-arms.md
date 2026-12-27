# Co-op: "my real arms"

The partner sees your upper arms, forearms and hands follow your controllers, and your head turn and tilt with your headset.
Setting: VR menu "Show my real arms to my partner" (`vr_coop_arms`, on). `LARECOMP_COOP_REAL_ARMS=0|1` overrides it.

## Design: the sender edits its own captured pose

`coop_pose.c` captures the sender's Link ([pose replay](coop-pose-replay.md)); an edit hook (`coop_arms_glue.c`, `coop_arms.c`) moves the arm, hand and head matrices
before they are kept. So the wire format does not change, old and new builds connect, and only the sender knows when its own view holds the hands.

One change on the receiver: Zelda's hand models know only the forearm, so `zelda_skin.c` takes the turn of the replayed hand piece for them (`coop_skin_set_hand`).

## When the arms are real

Only in first person while the view draws the hands at the controllers. Climbing, hanging, swimming, crawling, ropes, the Loftwing, the item camera, cutscenes and a
flat-screen player keep the game's animation; so does a controller lost for 1.5 s. Each arm blends over 200 ms.

## The solve

* Upper arm length from the game's bones (29 units), forearm 26.5: the wrist never goes further than 55 units from the shoulder.
* Hands are relative to the sender's eyes and placed the same way relative to Link's head bone, so a step in the room does not stretch the arms.
* Elbow down, out and a little back, fading to out-and-back where that would point along the arm (no flipping).
* Forearm roll is spread 20 % shoulder, 45 % elbow, 35 % wrist.
* Head: yaw from view minus facing, pitch and roll from the headset, turned about the neck, clamped to 70 / 45 / 35 degrees.
* A held sword or shield moves with its hand.

There are no finger poses: Link's hands are two rigid meshes.

Test: `LARECOMP_COOP_ARMS_FAKE=clock:6`, `LARECOMP_COOP_ARMS_FAKE_XR=1`, `LARECOMP_COOP_ARMS_LOG=1`; `sshd/tests/test_coop_arms.c`.
