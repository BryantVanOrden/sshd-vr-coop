"""All English dialogue of your copy: text, pages, choices, speaker, kind. Output is game text: keep it in work/ (git-ignored).

  python -I sshd/tools/voices/extract.py --romfs extracted/romfs --out work/voices

Writes dialogue.jsonl (one message per line), dialogue.tsv (the same for reading), summary.txt and actor_doubts.tsv. Who speaks also comes from the
placed characters (actors.py, read from <out>/actors.jsonl; delete that file after changing actors.py's tables).
A message is found again at run time by its label (the string the message window loads), see runtime/hle/voices.c.
"""
import argparse, collections, json, os, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import actors, msgfiles, speakers  # noqa: E402

SYSTEM_FILES = ('000-', '001-', '002-', '007-', '010-', 'word', '198-', 'main')
SIGN_WINDOWS = {6, 7, 8}
UI_WINDOWS = set(range(10, 30)) | {31, 32, 33, 34, 35, 36}
WORDS_PER_SECOND = 2.5  # assumption for the hours estimate (150 words a minute)


def lines_per_page(window):
    return 2 if window in (9, 30) else 4  # dTagProcessor_c::getMaxNumLines


PLACEHOLDER = r'\{[\w:]+\}'


def plain(raw, names_item, words):
    """-> (text, [choice texts], info). The player's name is {player}; a number the game fills in is {number:<argument>[:<digits>]},
    a name {arg:<argument>}. A box's turn timer (tag 1.5) is left in the text as a counts value between two 0x01 characters, for pages()."""
    out, choices, info = [], [], {}
    for t in msgfiles.tokens(raw):
        if t[0] == 'text':
            (choices[-1] if choices else out).append(t[1])
            continue
        if t[0] == 'end':
            continue
        _, group, number, args = t
        add = None
        if group == 1 and number <= 3:
            choices.append([])
        elif group == 1 and number == 4:
            info['pauses'] = info.get('pauses', 0) + 1
        elif group == 1 and number == 5 and len(args) >= 2:
            info['auto_frames'] = info.get('auto_frames', 0) + int.from_bytes(args[:2], 'big')
            add = '\x01%d\x01' % int.from_bytes(args[:2], 'big')
        elif group == 2 and number == 0:
            add = '{player}'
        elif group == 2 and number == 1:
            add = names_item.get(int.from_bytes(args[:2], 'big'), '{item}')
        elif group == 2 and number == 2:
            add = '{arg:%d}' % int.from_bytes(args[:4], 'big')
        elif group == 2 and number == 3:
            digits = args[4] if len(args) > 4 else 0
            add = '{number:%d%s}' % (int.from_bytes(args[:4], 'big'), ':%d' % digits if digits else '')
        elif group == 2 and number in (4, 5):
            add = '{button}'
        elif group == 3 and number == 4 and args:
            add = words.get(args[0], '{word}')
        if add:
            (choices[-1] if choices else out).append(add)
    return ''.join(out), [' '.join(''.join(c).split()) for c in choices], info


def pages(text, window):
    lines, n = text.split('\n'), lines_per_page(window)
    out, frames = [], []
    for i in range(0, len(lines), n):
        chunk = ' '.join(lines[i:i + n])
        frames.append(sum(map(int, re.findall('\x01([0-9]+)\x01', chunk))))
        out.append(' '.join(re.sub('\x01[0-9]+\x01', '', chunk).split()))
    while out and not out[-1]:
        out.pop()
        last = frames.pop()
        if frames:
            frames[-1] += last
    return out, frames


def category(mfile, label, window, pgs, choices):
    if mfile.startswith(('000-', '198-')):
        return 'test'
    if mfile.startswith(SYSTEM_FILES):
        return 'system'
    if mfile.startswith('003-'):
        return 'item'
    if mfile.startswith('004-'):
        return 'object'
    if mfile.startswith('005-'):
        return 'tutorial'
    if mfile.startswith('008-'):
        return 'hint'
    if window == 5:
        return 'item'
    if window in SIGN_WINDOWS or re.match(r'TELOP|F1_SEKIBAN|MT_Stone|MT_Title', label or ''):
        return 'sign'
    if window == 9:
        return 'object'
    if window in UI_WINDOWS or (window == 0 and '-Demo' not in mfile) or re.match(r'(BOSS|REWARD)_NAME', label or ''):
        return 'menu'
    if not any(re.search(r'[A-Za-z]', re.sub(PLACEHOLDER, 'x', p)) for p in pgs + choices):
        return 'silent'
    return 'spoken'


def load(romfs, table=()):
    arcs = msgfiles.archives(romfs)
    names = {}
    for label, _, raw in msgfiles.msbt(arcs['009-SpeakerName.msbt'][1]):
        names[int(label.split('_')[1])] = ''.join(t[1] for t in msgfiles.tokens(raw) if t[0] == 'text').strip()
    items, words = {}, {}
    for label, _, raw in msgfiles.msbt(arcs['003-ItemGet.msbt'][1]):
        m = re.fullmatch(r'NAME_ITEM_(\d{3})', label or '')
        if m:
            items[int(m[1])] = ' '.join(plain(raw, {}, {})[0].split())
    for label, _, raw in msgfiles.msbt(arcs['word.msbt'][1]):
        m = re.fullmatch(r'lang:word:(\d+):01', label or '')
        if m:
            words[int(m[1])] = plain(raw, {}, {})[0]

    rows, flows = [], {}
    for mfile, (arc, data) in sorted(arcs.items()):
        if not mfile.endswith('.msbt') or mfile.startswith('009-'):
            continue
        stem = mfile[:-5]
        first = len(rows)
        for index, (label, attr, raw) in enumerate(msgfiles.msbt(data)):
            window, position, who_byte = (list(attr) + [0, 0, 0])[:3]
            text, choices, info = plain(raw, items, words)
            pgs, frames = pages(text, window)
            choices = [re.sub('\x01[0-9]+\x01', '', c) for c in choices]
            who, source = speakers.assign(stem, label, window, who_byte, names, ' '.join(pgs))
            row = dict(file=stem, arc=arc, index=index, label=label, window=window, position=position,
                       kind=category(stem, label, window, pgs, choices), speaker=who, source=source,
                       pages=pgs, choices=choices)
            row.update(info)
            if any(frames):
                row['page_frames'] = frames
            rows.append(row)
        if stem + '.msbf' in arcs:
            flows[stem] = (first, msgfiles.flow_components(arcs[stem + '.msbf'][1]))

    # a conversation flow whose named lines all have one speaker (Fi aside: she comments on anyone's talk) names the others
    for stem, (first, comps) in flows.items():
        for entries, indices in comps:
            here = [rows[first + i] for i in indices if first + i < len(rows) and rows[first + i]['file'] == stem]
            for r in here:
                r['flow'] = entries[:4]
            who = {r['speaker'] for r in here if r['speaker'] and r['speaker'] != 'Fi'}
            if len(who) == 1:
                for r in here:
                    if not r['speaker'] and r['source'] != 'anon':
                        r['speaker'], r['source'] = next(iter(who)), 'flow'
    for r in rows:
        if not r['speaker']:
            r['standin'] = speakers.standin_of(r['file'], r['label'])
    actors.apply(rows, table, speakers.ROBOT_TIC)
    return rows


def words_of(s):
    return len(re.sub(PLACEHOLDER, 'x', s).split())


def summary(rows):
    out = []
    kinds = collections.defaultdict(lambda: [0, 0, 0])
    for r in rows:
        k = kinds[r['kind']]
        k[0] += 1
        k[1] += len(r['pages'])
        k[2] += sum(map(words_of, r['pages']))
    out.append('kind        messages  pages   words')
    for k, v in sorted(kinds.items(), key=lambda kv: -kv[1][2]):
        out.append('%-11s %8d %6d %7d' % (k, *v))
    spoken = [r for r in rows if r['kind'] == 'spoken']
    words = sum(words_of(p) for r in spoken for p in r['pages'])
    opts = [(r['file'], c) for r in spoken for c in r['choices'] if re.search('[A-Za-z]', c)]
    ow = sum(words_of(c) for _, c in opts)
    hours = lambda w: w / WORDS_PER_SECOND / 3600
    pages_n = sum(1 for r in spoken for p in r['pages'] if re.search('[A-Za-z]', p))
    out += ['', 'spoken pages (audio clips): %d, words %d, %.1f h of audio at %.1f words/s' % (pages_n, words, hours(words), WORDS_PER_SECOND),
            'reply options: %d (%d words); spoken by Link AND by Zelda: %d clips, %.2f h' % (len(opts), ow, 2 * len(opts), 2 * hours(ow)),
            'total: %d clips, %.1f h' % (pages_n + 2 * len(opts), hours(words + 2 * ow))]
    src = collections.Counter()
    for r in spoken:
        src[r['source']] += len(r['pages'])
    total = sum(src.values())
    out += ['', 'speaker of the spoken pages, by source (of %d):' % total]
    out += ['  %-7s %5d  %4.1f %%' % (k, v, 100 * v / total) for k, v in src.most_common()]
    group = sum(len(r['pages']) for r in spoken if r['speaker'] and r['speaker'].endswith('*'))
    out.append('  of the assigned, %d pages only to a group voice (name ends in *)' % group)
    per = collections.Counter()
    for r in spoken:
        per[r['speaker'] or '(unknown)'] += sum(map(words_of, r['pages']))
    out += ['', 'spoken words per speaker (%d speakers):' % (len(per) - ('(unknown)' in per))]
    out += ['  %-22s %6d' % kv for kv in per.most_common()]
    flags = collections.Counter()
    for r in spoken:
        for p in r['pages']:
            for f in ('{player}', '{button}', '{number', '{arg', '{item}', '{word}'):
                flags[f] += f in p
    out += ['', 'spoken pages containing: ' + ', '.join('%s %d' % (k if k.endswith('}') else k + '}', v) for k, v in flags.items())]
    out.append('spoken messages with an auto-advance time (cutscene pacing): %d' % sum('auto_frames' in r for r in spoken))
    unk = collections.Counter()
    for r in spoken:
        if not r['speaker']:
            unk[r['file']] += len(r['pages'])
    alone = collections.Counter()
    for r in spoken:
        if not r['speaker']:
            alone[r['standin']] += len(r['pages'])
    out += ['', 'unknown speaker, pages per stand-in voice: ' + ', '.join('%s %d' % kv for kv in alone.most_common())]
    out += ['', 'unknown speaker, pages per file: ' + ', '.join('%s %d' % kv for kv in unk.most_common())]
    grouped = [r for r in spoken if not r['speaker'] and r.get('flow')]
    out.append('of the unknown, %d pages sit in %d named conversation flows (one flow is normally one person: a stable voice each)'
               % (sum(len(r['pages']) for r in grouped), len({(r['file'], r['flow'][0]) for r in grouped})))
    return '\n'.join(out) + '\n'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--romfs', required=True)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    rows = load(a.romfs, actors.load(a.romfs, os.path.join(a.out, 'actors.jsonl')))
    actors.write_doubts(os.path.join(a.out, 'actor_doubts.tsv'), rows)
    path = os.path.join(a.out, 'dialogue.jsonl')   # (generators read it while we work: replaced in one step)
    with open(path + '.tmp', 'w', encoding='utf-8') as f:
        for r in rows:
            f.write(json.dumps(r, ensure_ascii=False) + '\n')
    os.replace(path + '.tmp', path)
    with open(os.path.join(a.out, 'dialogue.tsv'), 'w', encoding='utf-8') as f:
        f.write('file\tlabel\tkind\tspeaker\tsource\tpage\ttext\n')
        for r in rows:
            for i, p in enumerate(r['pages']):
                f.write('\t'.join([r['file'], r['label'] or '', r['kind'], r['speaker'] or '', r['source'], str(i), p]) + '\n')
            for i, c in enumerate(r['choices']):
                f.write('\t'.join([r['file'], r['label'] or '', r['kind'], 'player', 'choice', 'c%d' % i, c]) + '\n')
    text = summary(rows)
    with open(os.path.join(a.out, 'summary.txt'), 'w', encoding='utf-8') as f:
        f.write(text)
    print(text)


if __name__ == '__main__':
    main()
