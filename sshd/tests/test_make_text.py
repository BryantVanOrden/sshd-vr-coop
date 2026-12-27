"""sshd/tools/prompts/make_text.py on made-up messages: python -B -P sshd/tests/test_make_text.py"""
import os, struct, sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
sys.path.insert(0, os.path.join(ROOT, 'sshd', 'tools', 'prompts'))
import make_text as m  # noqa: E402

checks = [0, 0]


def check(x, what=''):
    checks[0] += 1
    if not x:
        checks[1] += 1
        print('FAIL line', sys._getframe(1).f_lineno, what)


def tag(group, number, args=b''):
    return struct.pack('>HHHH', 0x0E, group, number, len(args)) + args


def msg(*parts):
    return b''.join(p if isinstance(p, bytes) else p.encode('utf-16-be') for p in parts) + b'\0\0'


SOUND, COLOUR, BUTTON_X = tag(1, 9, b'\0\1'), tag(0, 3, b'\0\0'), tag(2, 4, b'\x1e\xcd')
raw = msg(SOUND, 'Old first\nPress ', COLOUR, BUTTON_X, tag(1, 17, b'\x0b\xcd'), '\nlast')
new = m.reword(raw, [(1, 1, ['Hold {ZR}'])])
check(m.plain_line(new) == 'Old first / Hold [ZR] / last', m.plain_line(new))
check(SOUND in new and tag(1, 17, b'\x0b\xcd') in new, 'sounds and waits stay')
check(COLOUR not in new and BUTTON_X not in new, 'the old line\'s colour and picture go')
check(m.picture('ZR') in new and m.units(new).index('\n') > 0)
try:
    m.reword(raw, [(2, 3, ['a', 'b'])])
    check(False, 'a rule past the end')
except AssertionError:
    check(True)

body = m.build_txt2([msg('one'), msg('two')], 40)
check(len(body) == 40 and struct.unpack_from('>III', body) == (2, 12, 20))
try:
    m.build_txt2([msg('far too long for it')], 20)
    check(False, 'too long')
except AssertionError:
    check(True)

check(m.say('Press {button:1e} now.', 'nintendo') == 'Press the X button now.')
check(m.say('Press {button:1e} now.', 'xbox') == 'Press the Y button now.')
check(m.say('Press and hold {button:10}.', 'touch') == 'Squeeze and hold the left grip at your hip.')
check(m.say('Press the {button:29} button.', 'playstation') == 'Press the R 2 button.')
check(m.say('Press {button:08} and look.', 'touch') == 'Tilt the left stick and look.')
check(m.say('See me above {button:1e}!', 'touch') == 'See me above the button!')
check(m.say('Press {button:25} for help.', 'touch') is None, 'no Touch control: no line')
check(m.say('Go {button:14} there.', 'xbox') == 'Go the button there.')

rec = m.dat_record('a/b.arc', 16, b'abcd', b'efgh')
check(rec[:7] == b'a/b.arc' and struct.unpack_from('<III', rec, 64) == (16, 4, m.TOUCH) and rec[76:] == b'abcdefgh')
check(m.dat([rec])[:8] == b'SPT1\1\0\0\0')

from rules import PAD, TOUCH  # noqa: E402
for rules in (TOUCH, PAD):
    for key, rule in rules.items():
        for first, last, lines in rule:
            check(last - first + 1 == len(lines) and all(ord(c) < 128 for line in lines for c in line), key)

print('test_make_text: %d checks, %s' % (checks[0], 'FAILED' if checks[1] else 'all passed'))
sys.exit(1 if checks[1] else 0)
