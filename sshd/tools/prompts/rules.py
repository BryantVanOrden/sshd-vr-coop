"""Our own sentences for the messages that name controls which are not the ones in use. No game text in this file.

A rule replaces whole lines of one message: (first line, last line, [our lines]); as many lines as were there, so the game's paging stays.
{A} {B} {X} {Y} {L} {ZL} {R} {ZR} {UP} {DOWN} in a line becomes the game's own picture of that Switch input (drawn for the controls in use).
The other tags of the replaced lines (sounds, gestures, waits) are kept by make_text.py; colours and pictures of the old lines are not.
Which control does what: sshd/docs/button-prompts.md."""

# ---- VR (Quest Touch). The motion texts are the ones the game shows there.
TOUCH = {}


def cap(label, *lines, first=0, file='005-Tutorial'):
    TOUCH.setdefault((file, label), []).append((first, first + len(lines) - 1, list(lines)))


cap('CPT_BOW_01', 'Point your right hand', 'to aim. Press {Y}', 'to center your aim.')
cap('CPT_BOW_03', 'Keep holding {ZR} until', 'the bow is fully drawn', 'to charge a shot to', 'full power. Let go of', '{ZR} to shoot.')
cap('CPT_PACHINKO_01', 'Hold your right hand', 'level, and aim', 'with the cursor. Center', 'your aim with {Y}.')
cap('CPT_PICK_UP_02', 'Point your right hand up', 'and swing it forward to', 'throw the item.')
cap('CPT_PICK_UP_03', 'Point your right hand', 'down and swing it', 'forward to roll. Heavy', "items can't be rolled.")
cap('CPT_BOMB_BAG_01', 'Point your right hand up', 'and swing it forward', 'to throw.')
cap('CPT_BOMB_BAG_02', 'Point your right hand', 'down and swing it', 'forward to roll. Twist', 'to add spin.')
cap('CPT_BEATLE_02', 'Tilt your right hand', 'left or right to steer.', 'Aim up or down to climb', 'or descend.')
cap('CPT_BUTTERFLY_NET_03', 'Quickly wave your', 'right hand to', 'catch the insect.')
cap('CPT_WHIP_01', 'Whip your right hand in', 'the direction you want', 'to whip.')
cap('CPT_SCOOP_LV2_02', 'Shake your right hand', 'to attack with the gloves.')
cap('CPT_SWIM_LV1_02', 'While holding {A},', 'tilt your right hand', 'to swim.')
cap('CPT_SWIM_LV1_03', 'Squeeze the left grip', 'to spin. While ', 'spinning, swim to', 'the surface to leap', 'out of the water.')
cap('CPT_HARP_02', 'While pressing {A},', 'move your right hand', 'to strum the harp.')
cap('CPT_HARP_03', 'While pointing ahead,', 'move your right', 'hand left and', 'right in time with the', 'movement.')
cap('CPT_NORMAL_03', 'Squeeze the left grip', 'while dashing to do', 'a forward roll.')
cap('CPT_SWORD_01', 'Swing your right hand', 'just how you want to', 'swing your sword.')
cap('CPT_SWORD_02', 'Jab your right hand', 'forward to thrust', 'your sword.')
cap('CPT_SWORD_03', 'Swing both hands', 'together to perform a', 'spin attack. Horizontal', 'and vertical motions will', 'produce different attacks.')
cap('CPT_SWORD_LV1_01', 'Swing your right hand', 'just how you want to', 'swing your sword. Jab', 'it forward to thrust.')
cap('CPT_SWORD_LV1_02', 'Swing both hands', 'together to perform a', 'spin attack. Horizontal', 'and vertical motions will', 'produce different attacks.')
cap('CPT_SHIELD_01', 'Squeeze the left grip', 'to ready your shield.', 'Swing your sword to', 'return to your normal', 'stance.')
cap('CPT_SHIELD_02', 'Squeeze the left grip', 'again to bash your shield', 'forward. Time it just', 'right for the full effect.')
cap('CPT_DIVING_01', 'Tilt your right hand to', 'control your movement as', 'you skydive through the air.')
cap('CPT_BIRD_01', 'Tilt your right hand to', 'turn. Swing it up and', 'down to gain altitude.', 'To speed up, glide down', 'at a sharp angle.')
cap('CPT_LOOK_01', 'Point your right hand', 'ahead and move', 'the cursor to look', 'around.')
cap('CPT_CLIMB_02', 'While moving, flick your', 'right hand to leap.')
cap('CPT_TIGHTROPE_02', 'To keep balance, hold', 'your hands like a pole', 'and lower the one away', 'from your lean.')
cap('CPT_TIGHTROPE_03', 'Shake your right hand', 'up and down to jostle the', 'rope.')
cap('CPT_HANG_TIGHTROPE_03', 'Shake your right hand', 'to jostle the rope.')
cap('CPT_SWING_01', 'Swing your right hand', 'to swing on the rope.', 'Press {B} to stop', 'swinging.')
cap('CPT_BOSSKEY_01', 'Point your right hand at', 'the key and press', '{A} to grab the key.')
cap('CPT_BOSSKEY_02', 'While holding the key,', 'tilt and move your ', 'right hand to rotate', 'it. Press {ZR} to reset', 'the key position.')
cap('CPT_TROLLEY_01', 'Tilt your right hand to', 'avoid flying off the rails.')
cap('CPT_TROLLEY_03', 'When approaching the', 'end of a set of tracks,', 'shake your right hand', 'to jump.')
cap('CPT_MINI_DIVING_01', 'While skydiving, tilt your', 'right hand to move in', 'the air.')
cap('CPT_MINI_INSECT_02', 'Swing your right hand', 'quickly to catch insects.')
cap('CPT_CATAPULT_02', 'Move the cursor with', 'your right hand, and', 'press {ZR} to fire.', 'You can press {Y} to', 'center your aim.')
cap('CPT_LADDER_02', 'Shake your right hand', 'to climb or descend', 'quickly.')
cap('CPT_BIGSWORD_01', 'Swing your right hand', 'just how you want to', 'swing your sword.')
cap('CPT_GISIKI_02', 'Tilt your right hand to', 'control your movement as', 'you skydive through the air.')

PANEL = '010-ControllPanel'
for _n, _t in (('00', 'Aim, then hold {ZL}'), ('01', 'While moving, hold {B}'), ('02', 'While dashing: left grip'),
               ('03', 'Steer: tilt hand\tClimb: swing'), ('10', 'Charge {X}\tSlow {B}'), ('04', 'Swing your right hand'),
               ('05', 'Thrust right hand'), ('06', 'Swing both hands'), ('07', 'Hold {ZL}, push left'),
               ('08', 'Press left grip'), ('09', 'Left grip as foes strike'), ('11', '{RS} moves the camera')):
    cap('TUT_J_M' + _n, _t, file=PANEL)

cap('SYS_GYRO_00', 'Point your right hand ahead and', 'press {Y}.', file='002-System')
cap('SYS_GYRO_00', 'during the game, point your right hand', 'ahead and press {Y} at any time to reset it.', first=4, file='002-System')
cap('Harp_15', 'Point your right hand forward', 'to ready the harp to play!', file='501-Inpa')

# ---- the lines that ask for Help (D-pad right): Touch has no control for it, so they say what to do without it
cap('KEN1_024', "When you can't go any further, look", 'around you with great care.', 'The way onward should show itself', 'to those who search.', first=4, file='006-1KenseiNormal')
cap('KEN9_047', 'To roll, squeeze your left grip', 'while you are dashing.', first=4, file='006-9KenseiNormal')
cap('KEN9_056', 'Watch the signs at the edges of your', 'view. They name what you can do.', first=4, file='006-9KenseiNormal')
cap('ZEL_08_03', 'While riding your Loftwing, try', 'each of its moves until you know', 'them all by heart.', file='102-Zelda')
cap('FR_03_15', 'If you forget any of this, practice.', file='114-Friend')
cap('FR_03_15', 'There is no better way to keep', 'it all in your head, you know.', 'Pretty handy, huh?', first=4, file='114-Friend')
cap('CAP_14_05', 'just swing your right hand.', first=5, file='119-Captain')
cap('TOWN4_02', "don't know. Don't be too proud to", 'ask if you need a pointer or two.', first=5, file='122-Town4')
cap('TOWN4_02_01', 'Hi there! I hope you ask for', 'help whenever you need it.', file='122-Town4')
cap('F1_SWORD_05', 'try rolling into things to see', 'what shakes loose.', first=9, file='200-Forest')
cap('F1_SWORD_08', 'Should you forget this procedure,', 'simply tap {ZR} and observe', 'the result.', first=8, file='200-Forest')
cap('FR_D1_SW_07', 'and press {ZR} again to send it', 'on its way.', first=9, file='201-ForestD1')
cap('MT_F1_MZ_48', 'If you forget how, just pick something', 'up and give it a try.', first=8, file='300-Mountain')
cap('DS_15_03', 'To use your bow, press and hold', '{ZR}, take aim with your right hand,', 'and let go to loose an arrow.', first=8, file='401-DesertD2')
cap('Bad_03_03', 'If you forget the controls, simply', "try things while you're steering the", 'Groosenator! You will get the basics!', file='500-CenterField')

# ---- a regular pad, a Steam Controller or keys: the game's own button texts are right; only these two name a Joy-Con
PAD = {
    ('002-System', 'SYS_GYRO_00'): [(0, 1, ['Point the controller at the screen and', 'press {Y}.']),
                                    (4, 5, ['during the game, point the controller at the', 'screen and press {Y} at any time to reset it.'])],
    ('501-Inpa', 'Harp_15'): [(0, 1, ['Point the controller forward', 'to ready the harp to play!'])],
}
