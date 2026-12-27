"""On-screen texts and spoken lines that name the controls in use, from the player's own game files plus our sentences (rules.py).

  python -P sshd/tools/prompts/make_text.py --romfs extracted/romfs --out work/buttons [--install work/voices]

Writes into --out (git-ignored: it holds game text):
  prompts_en.dat       what runtime/hle/prompt_text.c writes over the message files as the game reads them (the pack format is in prompt_text_core.h)
  spoken_buttons.jsonl the spoken pages per scheme: {"file", "label", "page", "scheme", "text"} (sshd/tools/voices/generate.py --buttons)
  reworded.tsv         every changed message, old and new, to be read by a person
--install copies prompts_en.dat and spoken_buttons.jsonl into the voice tools' work folder (the generator reads the second beside dialogue.jsonl;
prompts_en.dat goes to the game's voices/ folder with the packs)."""
import argparse, json, os, re, shutil, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(1, os.path.join(HERE, '..', 'voices'))
import rules  # noqa: E402
import extract, msgfiles, ttslib, voicekeys  # noqa: E402

LANG = 'US/Object/en_US'
TOUCH, PAD = 1, 2   # the variants in prompts_en.dat
# the argument of the picture tag (2,4) for each Switch input (sshd/docs/button-prompts.md)
ARG = dict(A=0x00, B=0x01, Y=0x1d, X=0x1e, L=0x26, ZL=0x07, R=0x28, ZR=0x29, UP=0x10, DOWN=0x11, RS=0x32, PLUS=0x03, MINUS=0x02)
# how each input is said, per scheme ("the ..." is put in front)
CONTROLS = ('A', 'B', 'X', 'Y', 'MINUS', 'PLUS', 'ZL', 'ZR', 'L', 'R', 'UP', 'DOWN', 'LEFT', 'RIGHT', 'LS', 'RS', 'LS_PRESS', 'RS_PRESS')
INPUT_OF = {}
for _name, _codes in (('A', (0x00, 0x1b)), ('B', (0x01, 0x1c)), ('MINUS', (0x02, 0x1f)), ('PLUS', (0x03, 0x20)), ('ZL', (0x07, 0x27)), ('Y', (0x1d,)), ('X', (0x1e,)),
                      ('L', (0x26,)), ('R', (0x28,)), ('ZR', (0x29,)), ('UP', (0x10, 0x22)), ('DOWN', (0x11, 0x23)), ('LEFT', (0x12, 0x24)),
                      ('RIGHT', (0x13, 0x25)), ('LS_PRESS', (0x2f,)), ('RS_PRESS', (0x37,)),
                      ('LS', (0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x30, 0x31)),
                      ('RS', (0x32, 0x33, 0x34, 0x35, 0x36, 0x38, 0x39))):
    for _c in _codes:
        INPUT_OF[_c] = _name
# (the regular pads by position, as the pictures: Switch A is on the right, which an Xbox pad calls B and a PlayStation pad Circle)
SAID = {
    'touch': dict(A='A button', B='B button', X='right grip at your hip', Y='Y button', MINUS='right stick click', PLUS='menu button', ZL='left trigger',
                  ZR='right trigger', L='left grip', R='right grip', UP='left grip at your hip', DOWN='left X button', LS='left stick', RS='right stick',
                  LS_PRESS='left stick click'),
    'nintendo': dict(A='A button', B='B button', X='X button', Y='Y button', MINUS='minus button', PLUS='plus button', ZL='Z L button', ZR='Z R button',
                     L='L button', R='R button', UP='up button', DOWN='down button', LEFT='left button', RIGHT='right button', LS='left stick',
                     RS='right stick', LS_PRESS='left stick click', RS_PRESS='right stick click'),
    'xbox': dict(A='B button', B='A button', X='Y button', Y='X button', MINUS='view button', PLUS='menu button', ZL='left trigger', ZR='right trigger',
                 L='left bumper', R='right bumper', UP='up button', DOWN='down button', LEFT='left button', RIGHT='right button', LS='left stick',
                 RS='right stick', LS_PRESS='left stick click', RS_PRESS='right stick click'),
    'playstation': dict(A='Circle button', B='Cross button', X='Triangle button', Y='Square button', MINUS='create button', PLUS='options button',
                        ZL='L 2 button', ZR='R 2 button', L='L 1 button', R='R 1 button', UP='up button', DOWN='down button', LEFT='left button',
                        RIGHT='right button', LS='left stick', RS='right stick', LS_PRESS='L 3 button', RS_PRESS='R 3 button'),
}
SCHEMES = ('touch', 'nintendo', 'xbox', 'playstation')   # voices; a Steam Controller's lines are the xbox ones, keys keep "the button"


# ---- a message as a list of units: a str is one character, bytes are one whole tag
def units(raw):
    out, i = [], 0
    while i + 1 < len(raw):
        ch = struct.unpack_from('>H', raw, i)[0]
        if ch == 0:
            break
        if ch == 0x0E:
            size = 8 + struct.unpack_from('>H', raw, i + 6)[0]
        elif ch == 0x0F:
            size = 6
        else:
            out.append(chr(ch))
            i += 2
            continue
        out.append(raw[i:i + size])
        i += size
    return out


def encode(us):
    return b''.join(u if isinstance(u, bytes) else struct.pack('>H', ord(u)) for u in us) + b'\0\0'


def tag_is(u, group, number=None):
    return isinstance(u, bytes) and u[:2] == b'\0\x0e' and struct.unpack_from('>H', u, 2)[0] == group and (number is None or struct.unpack_from('>H', u, 4)[0] == number)


def droppable(u):
    """colours and control pictures belong to the words they stand in; every other tag (sounds, gestures, waits) stays"""
    return tag_is(u, 0, 3) or tag_is(u, 2, 4) or tag_is(u, 2, 5) or (isinstance(u, bytes) and u[:2] == b'\0\x0f')


def picture(name):
    return struct.pack('>HHHHBB', 0x0E, 2, 4, 2, ARG[name], 0xCD)


def our_line(text):
    out = []
    for piece in re.split(r'(\{[A-Z]+\})', text):
        if re.fullmatch(r'\{[A-Z]+\}', piece):
            out.append(picture(piece[1:-1]))
        else:
            out.extend(piece)
    return out


def reword(raw, rule):
    """rule: [(first line, last line, [lines])] -> the new raw message"""
    lines = [[]]
    for u in units(raw):
        if u == '\n':
            lines.append([])
        else:
            lines[-1].append(u)
    for first, last, ours in rule:
        assert last < len(lines) and len(ours) == last - first + 1, 'rule lines %d-%d do not fit a message of %d lines' % (first, last, len(lines))
        old = [u for line in lines[first:last + 1] for u in line]
        lead = []
        for u in lines[first]:
            if not isinstance(u, bytes):
                break
            if not droppable(u):
                lead.append(u)
        tail = [u for u in old if isinstance(u, bytes) and not droppable(u) and u not in lead]
        new = [our_line(t) for t in ours]
        new[0] = lead + new[0]
        new[-1] = new[-1] + tail
        lines[first:last + 1] = new
    out = []
    for i, line in enumerate(lines):
        out += ([] if i == 0 else ['\n']) + line
    return encode(out)


# ---- the box: a line measured with the game's message font
def widths(path):
    """-> {character code: advance} of a brfnt"""
    with open(path, 'rb') as f:
        d = f.read()
    finf = d.index(b'FINF') + 8
    default = struct.unpack_from('>b', d, finf + 6)[0]
    cwdh, cmap = struct.unpack_from('>II', d, finf + 12)
    adv, out = {}, {None: default}
    while cwdh:
        first, last, nxt = struct.unpack_from('>HHI', d, cwdh)
        for i in range(first, last + 1):
            adv[i] = struct.unpack_from('>b', d, cwdh + 8 + 3 * (i - first) + 2)[0]
        cwdh = nxt
    while cmap:
        begin, end, method, _, nxt = struct.unpack_from('>HHHHI', d, cmap)
        if method == 0:
            base = struct.unpack_from('>H', d, cmap + 12)[0]
            pairs = [(c, base + c - begin) for c in range(begin, end + 1)]
        elif method == 1:
            pairs = [(c, struct.unpack_from('>H', d, cmap + 12 + 2 * (c - begin))[0]) for c in range(begin, end + 1)]
        else:
            pairs = [struct.unpack_from('>HH', d, cmap + 14 + 4 * i) for i in range(struct.unpack_from('>H', d, cmap + 12)[0])]
        for code, index in pairs:
            if index != 0xFFFF and index in adv:
                out[code] = adv[index]
        cmap = nxt
    return out


def line_widths(raw, font):
    """the width of every line (and tab column) of a message; a picture is as wide as two letters M"""
    out = [0]
    for u in units(raw):
        if u in ('\n', '\t'):
            out.append(0)
        elif isinstance(u, str):
            out[-1] += font.get(ord(u), font[None])
        elif tag_is(u, 2, 4) or tag_is(u, 2, 5):
            out[-1] += 2 * font.get(ord('M'), font[None])
    return out


# ---- MSBT: the text section, whole
def txt2(d):
    """-> (offset of the TXT2 section's body in the file, its length, [raw messages])"""
    E = '>' if d[8:10] == b'\xfe\xff' else '<'
    assert E == '>'
    n = struct.unpack_from(E + 'H', d, 14)[0]
    p = 32
    for _ in range(n):
        magic, size = d[p:p + 4], struct.unpack_from(E + 'I', d, p + 4)[0]
        if magic == b'TXT2':
            body = d[p + 16:p + 16 + size]
            count = struct.unpack_from(E + 'I', body, 0)[0]
            offs = list(struct.unpack_from(E + '%dI' % count, body, 4)) + [size]
            return p + 16, size, [body[offs[i]:offs[i + 1]] for i in range(count)]
        p = (p + 16 + size + 15) & ~15
    raise ValueError('no TXT2')


def build_txt2(messages, size):
    at, offs, body = 4 + 4 * len(messages), [], b''
    for m in messages:
        offs.append(at + len(body))
        body += m
    out = struct.pack('>I%dI' % len(messages), len(messages), *offs) + body
    assert len(out) <= size, 'the new texts are %d bytes longer than the file has room for' % (len(out) - size)
    return out + bytes(size - len(out))


def dat_record(path, off, orig, touch=None, pad=None):
    mask = (TOUCH if touch else 0) | (PAD if pad else 0)
    assert len(path) < 64 and all(v is None or len(v) == len(orig) for v in (touch, pad))
    return struct.pack('<64sIII', path.encode('ascii'), off, len(orig), mask) + orig + (touch or b'') + (pad or b'')


def dat(records):
    return b'SPT1' + struct.pack('<I', len(records)) + b''.join(records)


# ---- spoken lines
def say(page_text, scheme):
    """a page (extract.pages: every control picture is "{button:<hex>}") in the words of one scheme; None: a control this scheme has no word for"""
    out, missing = '', []

    def one(m):
        code = int(m[1], 16)
        if code not in INPUT_OF:   # arrows and map marks: not a control
            return '{button}'
        word = SAID[scheme].get(INPUT_OF[code])
        if not word:
            missing.append(INPUT_OF[code])
            return '{button}'
        before, after = m.string[:m.start()].rstrip(), m.string[m.end():].lstrip()
        if re.search(r'(?i)\babove( the)?$', before):   # (a place on the screen, where the picture is: not something to work)
            return '{button}'
        if scheme == 'touch' and 'grip' in word:   # a grip is squeezed
            verb = re.search(r'(?i)\b(p)ress(?=( and hold)?( the)?$)', before)
            if verb:
                changes[verb.start()] = ('Squeeze' if verb[1] == 'P' else 'squeeze', len('press'))
        if 'stick' in word and 'click' not in word and re.search(r'(?i)\bpress( the)?$', before):
            verb = re.search(r'(?i)\b(p)ress(?=( the)?$)', before)
            changes[verb.start()] = ('Tilt' if verb[1] == 'P' else 'tilt', len('press'))
        if re.match(r'(?i)button\b', after):
            word = re.sub(r' button$', '', word)
        return word if re.search(r'(?i)\bthe$', before) else 'the ' + word
    changes = {}
    pieces, at = [], 0
    for m in re.finditer(r'\{button:([0-9a-f]{2})\}', page_text):
        pieces.append((m.start(), m.end(), one(m)))
    for start, (word, size) in changes.items():
        pieces.append((start, start + size, word))
    for start, end, word in sorted(pieces):
        out += page_text[at:start] + word
        at = end
    out += page_text[at:]
    return None if missing else ttslib.spoken_text(out)


def marked_pages(raw, window, items, words):
    """the message's pages as extract.py makes them, but every control picture keeps its code: "{button:<hex>}" """
    marked = []
    for u in units(raw):
        if tag_is(u, 2, 4) or tag_is(u, 2, 5):
            marked += list('{button:%02x}' % u[8]) if tag_is(u, 2, 4) else list('{button}')
        elif isinstance(u, bytes):
            marked.append(u)
        else:
            marked.append(u)
    text = extract.plain(encode(marked), items, words)[0]
    return extract.pages(text, window)[0]


def build(romfs):
    """-> (dat bytes, spoken variant rows, reworded rows)"""
    base = os.path.join(romfs, *LANG.split('/'))
    arcs = msgfiles.archives(romfs)
    rows = extract.load(romfs)
    info = {(r['file'], r['label']): r for r in rows}
    items = {}
    for label, _, raw in msgfiles.msbt(arcs['003-ItemGet.msbt'][1]):
        m = re.fullmatch(r'NAME_ITEM_(\d{3})', label or '')
        if m:
            items[int(m[1])] = ' '.join(extract.plain(raw, {}, {})[0].split())
    words = {}
    for label, _, raw in msgfiles.msbt(arcs['word.msbt'][1]):
        m = re.fullmatch(r'lang:word:(\d+):01', label or '')
        if m:
            words[int(m[1])] = extract.plain(raw, {}, {})[0]
    amb = voicekeys.table(rows)
    font = widths(os.path.join(romfs, 'US', 'Font', 'en_US', 'normal_00.brfnt'))
    records, spoken, changed, seen, arc_bytes = [], [], [], set(), {}
    for mfile, (arc, data) in sorted(arcs.items()):
        if not mfile.endswith('.msbt') or mfile.startswith(('000-', '009-')):
            continue
        stem = mfile[:-5]
        if arc not in arc_bytes:
            with open(os.path.join(base, arc), 'rb') as f:
                arc_bytes[arc] = f.read()
        labels = [m[0] for m in msgfiles.msbt(data)]
        body_at, size, messages = txt2(data)
        if stem == '005-Tutorial':   # every motion caption (it has a button twin "...B") that names a Joy-Con must have a rule
            for i, label in enumerate(labels):
                said = plain_line(messages[i])
                assert 'Joy-Con' not in said or (label + 'B') not in labels or (stem, label) in rules.TOUCH, 'no rule for %s' % label
        variants = {'touch': list(messages), 'pad': list(messages)}
        box = max(w for raw in messages for w in line_widths(raw, font))   # the widest line the game itself has in this file
        for i, label in enumerate(labels):
            for kind, table in (('touch', rules.TOUCH), ('pad', rules.PAD)):
                rule = table.get((stem, label))
                if rule:
                    seen.add((kind, stem, label))
                    variants[kind][i] = reword(messages[i], rule)
                    changed.append((kind, stem, label, plain_line(messages[i]), plain_line(variants[kind][i])))
                    assert max(line_widths(variants[kind][i], font)) <= box, '%s %s: a line is wider than the box' % (stem, label)
                    assert 'Joy-Con' not in changed[-1][4], '%s %s still names a Joy-Con' % (stem, label)
            row = info.get((stem, label))
            if not row or row['kind'] not in ('spoken', 'sign') and not ttslib.is_item_get(row):
                continue
            original = marked_pages(messages[i], row['window'], items, words)
            touched = marked_pages(variants['touch'][i], row['window'], items, words)
            named = voicekeys.name(label, stem, amb)
            for page, text in enumerate(original):
                new = touched[page] if page < len(touched) else text
                if '{button:' not in text and new == text:
                    continue
                for scheme in SCHEMES:
                    said = say(new if scheme == 'touch' else text, scheme)
                    plain_said = ttslib.spoken_text(re.sub(r'\{button:[0-9a-f]{2}\}', '{button}', text))
                    if said and said != plain_said:
                        spoken.append(dict(file=stem, label=named, page=page, scheme=scheme, text=said))
        if variants['touch'] != messages or variants['pad'] != messages:
            orig = data[body_at:body_at + size]
            off = arc_bytes[arc].index(data) + body_at
            new = {k: build_txt2(v, size) if v != messages else None for k, v in variants.items()}
            records.append(dat_record('%s/%s' % (LANG, arc), off, orig, new['touch'], new['pad']))
    missing = [('touch',) + k for k in rules.TOUCH if ('touch',) + k not in seen] + [('pad',) + k for k in rules.PAD if ('pad',) + k not in seen]
    assert not missing, 'rules for messages the game does not have: %s' % missing
    return dat(records), spoken, changed


def plain_line(raw):
    s = ''.join(u if isinstance(u, str) else ('[%s]' % INPUT_OF.get(u[8], 'mark') if tag_is(u, 2, 4) else '[pic]' if tag_is(u, 2, 5) else '') for u in units(raw))
    return s.replace('\n', ' / ').replace('\t', ' | ')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--romfs', default='extracted/romfs')
    ap.add_argument('--out', default='work/buttons')
    ap.add_argument('--install', help='also copy prompts_en.dat and spoken_buttons.jsonl into this folder')
    a = ap.parse_args()
    if 'work' not in os.path.abspath(a.out).replace('\\', '/').split('/'):
        sys.exit('the output holds game text: --out must be inside the ignored work/ folder')
    data, spoken, changed = build(a.romfs)
    os.makedirs(a.out, exist_ok=True)
    with open(os.path.join(a.out, 'prompts_en.dat'), 'wb') as f:
        f.write(data)
    with open(os.path.join(a.out, 'spoken_buttons.jsonl'), 'w', encoding='utf-8', newline='\n') as f:
        for r in spoken:
            f.write(json.dumps(r, ensure_ascii=False) + '\n')
    with open(os.path.join(a.out, 'reworded.tsv'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('scheme\tfile\tlabel\tbefore\tafter\n')
        for c in changed:
            f.write('\t'.join(c) + '\n')
    if a.install:
        os.makedirs(a.install, exist_ok=True)
        for name in ('prompts_en.dat', 'spoken_buttons.jsonl'):
            shutil.copy(os.path.join(a.out, name), a.install)
    print('%d bytes of prompts_en.dat, %d messages reworded' % (len(data), len(changed)))
    for s in SCHEMES:
        mine = [r for r in spoken if r['scheme'] == s]
        print('%-12s %4d spoken pages, %5d words' % (s, len(mine), sum(len(r['text'].split()) for r in mine)))


if __name__ == '__main__':
    main()
