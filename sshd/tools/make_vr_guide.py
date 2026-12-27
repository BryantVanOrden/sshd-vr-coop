"""Animated GIF directions for the SSHD VR controls (sshd/docs/vr-views-controls.md).

One GIF per action: both Meta Quest Touch controllers (drawn here, no game data), the input highlighted (button press,
trigger pull, grip, stick move) or the hand motion traced (swing, thrust, raise, shake), and a caption with what it
does in Skyward Sword. Run:  python sshd/tools/make_vr_guide.py [outdir]   (default docs/vr-guide)
Needs Pillow. Font: fonts/Baloo2-SemiBold.ttf (SIL OFL, in the repo).
"""
import math
import os
import sys

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'docs', 'vr-guide')
W, H = 640, 450
BG = (24, 30, 38)
BODY = (70, 76, 88)
EDGE = (150, 156, 168)
LIT = (255, 210, 60)
TEXT = (235, 238, 242)
SUB = (160, 170, 185)
TRAIL = (90, 200, 255)

FONT_PATH = os.path.join(ROOT, 'fonts', 'Baloo2-SemiBold.ttf')


def font(size):
    try:
        return ImageFont.truetype(FONT_PATH, size)
    except OSError:
        return ImageFont.load_default()


F_TITLE, F_CAP, F_SMALL = font(30), font(20), font(15)

# controller geometry (centre x of each hand, in the 640x400 canvas)
HANDS = {'L': 190, 'R': 450}
CY = 205


def controller(d, hand, cx, cy, lit):
    """A Touch controller seen from above: tracking ring, body, two face buttons, stick, menu; trigger and grip as tabs."""
    sgn = -1 if hand == 'L' else 1
    # tracking ring
    d.ellipse((cx - 70, cy - 120, cx + 70, cy - 10), outline=EDGE, width=6)
    # handle / body
    d.rounded_rectangle((cx - 42, cy - 40, cx + 42, cy + 120), radius=34, fill=BODY, outline=EDGE, width=3)
    # trigger (front) and grip (inner side) tabs
    trig = (cx - 18, cy - 62, cx + 18, cy - 44)
    grip = (cx - sgn * 58 - 10, cy + 20, cx - sgn * 58 + 10, cy + 90)
    d.rounded_rectangle(trig, radius=6, fill=LIT if 'trigger' in lit else BODY, outline=EDGE, width=2)
    d.rounded_rectangle((min(grip[0], grip[2]), grip[1], max(grip[0], grip[2]), grip[3]), radius=8,
                        fill=LIT if 'grip' in lit else BODY, outline=EDGE, width=2)
    # stick
    sx, sy = cx - sgn * 10, cy - 8
    off = lit.get('stick', (0, 0))
    d.ellipse((sx - 20, sy - 20, sx + 20, sy + 20), fill=(50, 54, 64), outline=EDGE, width=2)
    d.ellipse((sx - 12 + off[0], sy - 12 + off[1], sx + 12 + off[0], sy + 12 + off[1]),
              fill=LIT if ('stick' in lit or 'click' in lit) else (40, 44, 52), outline=EDGE, width=2)
    # face buttons: R = A (lower) / B (upper), L = X (lower) / Y (upper)
    names = ('A', 'B') if hand == 'R' else ('X', 'Y')
    for i, name in enumerate(names):
        bx, by = cx + sgn * 14, cy + 34 - i * 30
        on = name in lit
        d.ellipse((bx - 12, by - 12, bx + 12, by + 12), fill=LIT if on else (40, 44, 52), outline=EDGE, width=2)
        d.text((bx, by), name, font=F_SMALL, fill=(20, 20, 20) if on else TEXT, anchor='mm')
    # menu / system button
    mx, my = cx + sgn * 16, cy + 74
    d.ellipse((mx - 7, my - 7, mx + 7, my + 7), fill=LIT if 'menu' in lit else (40, 44, 52), outline=EDGE, width=2)
    d.text((cx, cy + 140), 'Left' if hand == 'L' else 'Right', font=F_SMALL, fill=SUB, anchor='mm')


def frame(action, t):
    """One frame at phase t in [0, 1)."""
    im = Image.new('RGB', (W, H), BG)
    d = ImageDraw.Draw(im)
    d.text((W // 2, 30), action['title'], font=F_TITLE, fill=TEXT, anchor='mm')
    pulse = 0.5 + 0.5 * math.sin(t * 2 * math.pi)
    lits = {'L': {}, 'R': {}}
    for hand, inp in action.get('press', []):
        if inp == 'stick':
            ang = t * 2 * math.pi if action.get('stick_circle') else 0
            dx, dy = action.get('stick_dir', (0, -1))
            r = 8 * (0.4 + 0.6 * pulse)
            lits[hand]['stick'] = (int(dx * r + (math.cos(ang) * 6 if action.get('stick_circle') else 0)),
                                   int(dy * r + (math.sin(ang) * 6 if action.get('stick_circle') else 0)))
        elif pulse > 0.35 or action.get('hold'):
            lits[hand][inp] = True
    offs = {'L': (0, 0), 'R': (0, 0)}
    for hand, kind in action.get('motion', []):
        cx = HANDS[hand]
        pts = []
        for i in range(24):
            u = i / 23
            if kind == 'swing':      # a diagonal arc, right to left
                a = math.pi * (0.15 + 0.7 * u)
                pts.append((cx + 120 * math.cos(a) * (1 if hand == 'R' else -1) - (40 if hand == 'R' else -40), CY - 20 - 90 * math.sin(a)))
            elif kind == 'thrust':   # straight ahead (up in the picture)
                pts.append((cx, CY + 40 - 140 * u))
            elif kind == 'raise':    # up in front of you
                pts.append((cx + 20 * (1 if hand == 'L' else -1) * u, CY + 60 - 120 * u))
            elif kind == 'shake':    # quick left-right
                pts.append((cx + 40 * math.sin(u * 6 * math.pi), CY + 100 - 20 * u))
            elif kind == 'spin':     # wide horizontal circle
                pts.append((cx + 110 * math.cos(u * 2 * math.pi), CY + 40 * math.sin(u * 2 * math.pi)))
        n = max(2, int(len(pts) * t) + 1)
        d.line(pts[:n], fill=TRAIL, width=6, joint='curve')
        px, py = pts[n - 1]
        offs[hand] = (int((px - cx) * 0.35), int((py - CY) * 0.35))
    for hand, cx in HANDS.items():
        ox, oy = offs[hand]
        controller(d, hand, cx + ox, CY + oy, lits[hand])
    if action.get('hold'):   # a hold: a bar filling up while the input is held
        x0, x1, y = W // 2 - 120, W // 2 + 120, 62
        d.rounded_rectangle((x0, y, x1, y + 12), radius=6, outline=EDGE, width=2)
        d.rounded_rectangle((x0, y, x0 + max(12, int((x1 - x0) * t)), y + 12), radius=6, fill=LIT)
        d.text((x1 + 14, y + 6), 'hold', font=F_SMALL, fill=SUB, anchor='lm')
    d.text((W // 2, H - 52), action['does'], font=F_CAP, fill=LIT, anchor='mm')
    if action.get('note'):
        d.text((W // 2, H - 24), action['note'], font=F_SMALL, fill=SUB, anchor='mm')
    return im


ACTIONS = [
    dict(file='01-sword-swing', title='Swing the sword', does='Swing your right hand: Link swings the same way',
         motion=[('R', 'swing')], note='The direction of the swing matters - horizontal, vertical, diagonal'),
    dict(file='02-sword-stab', title='Stab', does='Thrust your right hand straight ahead', motion=[('R', 'thrust')]),
    dict(file='03-spin-attack', title='Spin attack', does='Swing both hands', motion=[('L', 'spin'), ('R', 'spin')]),
    dict(file='04-shield', title='Shield up', does='Squeeze the left grip (not at your hip)', motion=[('L', 'raise')],
         press=[('L', 'grip')], hold=True, note='Anywhere but the hip, the left grip is the shield'),
    dict(file='05-shield-bash', title='Shield bash', does='Squeeze the left grip again, or push your left hand forward', motion=[('L', 'shake')],
         note='A well-timed bash parries'),
    dict(file='06-draw-sword', title='Draw the sword', does='Right grip at your right shoulder', press=[('R', 'grip')],
         note='Reach over your shoulder and squeeze'),
    dict(file='07-lock-on', title='Lock on (Z-target)', does='Left trigger', press=[('L', 'trigger')]),
    dict(file='08-use-item', title='Use the held item', does='Right trigger: Slingshot, Bow, Clawshots, Beetle, bombs',
         press=[('R', 'trigger')], note='Aim with your right hand'),
    dict(file='09-action', title='Action / talk / pick up', does='Right A', press=[('R', 'A')]),
    dict(file='10-dash', title='Dash', does='Hold right B while you move', press=[('R', 'B')], hold=True),
    dict(file='11-back', title='Back / sheathe', does='Right B', press=[('R', 'B')]),
    dict(file='12-move', title='Move', does='Left stick: walk where you look', press=[('L', 'stick')], stick_dir=(0, -1)),
    dict(file='13-crouch-roll', title='Crouch / roll', does='Click the left stick: crouch. Roll: left grip while dashing', press=[('L', 'click')]),
    dict(file='14-turn', title='Turn', does='Right stick left / right (smooth or snap: VR menu)', press=[('R', 'stick')],
         stick_dir=(1, 0)),
    dict(file='15-map', title='Map', does='Click the right stick', press=[('R', 'click')]),
    dict(file='16-fi', title='Fi', does='Tap left X', press=[('L', 'X')], note='Talk to Fi, the dowsing target, hints'),
    dict(file='17-vr-menu', title='VR menu', does='Hold left X for 1 second', press=[('L', 'X')], hold=True,
         note='Settings, this guide, recenter. The card floats above your left hand; point with the right controller. Hold X again to close'),
    dict(file='18-dowse', title='Center the aim', does='Left Y', press=[('L', 'Y')]),
    dict(file='19-pause', title='Pause / Gear menu', does='Left Menu button', press=[('L', 'menu')]),
    dict(file='20-item-wheel', title='Item wheel', does='Hold the right trigger', press=[('R', 'trigger')], hold=True,
         note='Keep holding, pick with the right stick, let go'),
    dict(file='21-pouch', title='Adventure Pouch', does='Hold the right grip (not at shoulder or hip)', press=[('R', 'grip')], hold=True),
    dict(file='23-harp', title='Harp / Loftwing charge', does='Right grip at your right hip', press=[('R', 'grip')], hold=True),
    dict(file='24-look', title='Look around / dowsing', does='Hold the left grip at your left hip', press=[('L', 'grip')]),
    dict(file='22-recenter', title='Recenter', does='Hold both stick clicks for 1 second', press=[('L', 'click'), ('R', 'click')],
         hold=True, note='Forward is where you look now'),
]


def main():
    os.makedirs(OUT, exist_ok=True)
    for old in os.listdir(OUT):
        if old.endswith('.gif'):
            os.remove(os.path.join(OUT, old))
    nframes = 24
    for a in ACTIONS:
        frames = [frame(a, i / nframes) for i in range(nframes)]
        path = os.path.join(OUT, a['file'] + '.gif')
        frames[0].save(path, save_all=True, append_images=frames[1:], duration=60, loop=0, optimize=True)
        print(path)
    # an index page
    with open(os.path.join(OUT, 'README.md'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('# Skyward Sword VR - how to play\n\nThe same cards are in the game: hold left **X**, then "VR controls". The full table is in '
                '[vr-views-controls.md](../../sshd/docs/vr-views-controls.md). This page and its pictures are made by `sshd/tools/make_vr_guide.py`.\n\n')
        for a in ACTIONS:
            f.write(f"## {a['title']}\n\n![{a['title']}]({a['file']}.gif)\n\n{a['does']}." + (f" {a['note']}." if a.get('note') else '') + '\n\n')


if __name__ == '__main__':
    main()
