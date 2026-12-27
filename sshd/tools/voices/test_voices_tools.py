"""The voice tools without a model: python -P sshd/tools/voices/test_voices_tools.py  (made-up lines only; needs numpy and ffmpeg)"""
import json, os, sys, tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import audition, characters, ttslib, voicekeys  # noqa: E402

checks = [0, 0]


def check(x, what=''):
    checks[0] += 1
    if not x:
        checks[1] += 1
        print('FAIL', sys._getframe(1).f_lineno, what)


def rows():
    out = []
    for vid in characters.AUDITION:
        names = characters.VOICES[vid][0]
        for i in range(3):
            line = 'This is a made up test line number %d for the voice called %s today.' % (i, vid)
            stand = names[0].startswith('Stand-in')
            out.append(dict(kind='spoken', speaker=None if stand else names[0], standin=vid, source='rule', label='T_%s_%d' % (vid, i), window=1, pages=[line],
                            choices=['I will go there number %d.' % i]))
    return out


def test_audition(tmp):
    backend = ttslib.DryBackend()
    gate = ttslib.Gate(0, os.path.join(tmp, 'STOP'))
    out = os.path.join(tmp, 'audition')
    said = []
    data = [r for r in rows() if not r['label'].startswith('T_nackle')]
    made = audition.run(backend, gate, out, data, characters.AUDITION, log=said.append)
    check(made == (len(characters.AUDITION) - 1) * 3 * 2, made)
    check(sum(str(m).startswith('skipped') for m in said) == 1, 'too few lines: skipped, not the end of the run')
    index = json.load(open(os.path.join(out, 'index.json')))
    c = index['clips']['fi_2_2.wav']
    check(os.path.exists(os.path.join(out, 'fi_2_2.wav')))
    check(c['seed'] != index['clips']['fi_1_2.wav']['seed'] and c['seed'] == index['clips']['fi_2_1.wav']['seed'])
    check(c['seconds_audio'] > 0 and 'peak_vram_mib' in c and 'seconds_work' in c)
    check([k for k, *_ in backend.calls[:2]] == ['design', 'speak'])
    check(index['clips']['link_1_1.wav']['text'].startswith('I will go'))
    check(audition.run(backend, gate, out, data, characters.AUDITION, log=lambda m: None) == 0, 'a second run makes nothing')
    os.remove(os.path.join(out, 'impa_3_1.wav'))
    check(audition.run(backend, gate, out, data, characters.AUDITION, log=lambda m: None) == 1, 'only what is missing')
    audition.pick(tmp, 'zelda', 2)
    cast = json.load(open(os.path.join(tmp, 'cast.json')))
    check(cast['zelda']['ref_wav'].endswith('zelda_2_1.wav') and 'made up' in cast['zelda']['ref_text'])


def test_gate(tmp):
    waits, state = [], {'vram': 3000, 'ram': 8 * 1048576}

    def sleep(_):
        waits.append(1)
        state['vram'] = 9000

    g = ttslib.Gate(8704, os.path.join(tmp, 'STOP'), lambda: state['vram'], lambda: state['ram'], sleep, lambda m: None)
    g.before_load()
    check(len(waits) == 1, 'waits for room')
    g.check()
    state['vram'] = 250
    try:
        g.check()
        check(False, 'must stop under 300 MB')
    except ttslib.Stop:
        check(True)
    state['vram'] = 9000
    open(os.path.join(tmp, 'STOP'), 'w').close()
    try:
        g.check()
        check(False, 'stop file')
    except ttslib.Stop:
        check(True)
    os.remove(os.path.join(tmp, 'STOP'))


def test_text():
    s = ttslib.spoken_text
    check(s('Thanks, {player}!') == 'Thanks!', s('Thanks, {player}!'))
    check(s('{player}, look at this.') == 'Look at this.', s('{player}, look at this.'))
    check(s('Master {player}, she is near.') == 'Master, she is near.', s('Master {player}, she is near.'))
    check(s('I saw {player} there.') == 'I saw Link there.')
    check(s('Press {button} to jump.') == 'Press the button to jump.')
    check(s('Hold the {button} button.') == 'Hold the button.', s('Hold the {button} button.'))


def test_labels_header():
    """runtime/hle/voices_labels.h is what the game data here says (skipped without the extracted lines)"""
    rows = os.path.join(os.path.dirname(voicekeys.HEADER), '..', '..', 'work', 'voices', 'dialogue.jsonl')
    if os.path.exists(rows):
        with open(rows, encoding='utf-8') as f, open(voicekeys.HEADER, encoding='utf-8') as h:
            check(voicekeys.header(voicekeys.table([json.loads(line) for line in f])) == h.read(), 'run voicekeys.py again')


def main():
    base = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'work')
    os.makedirs(base, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=base) as tmp:
        test_audition(tmp)
        test_gate(tmp)
        test_text()
        test_labels_header()
    print('test_voices_tools: %d checks, %d failed' % tuple(checks))
    return 1 if checks[1] else 0


if __name__ == '__main__':
    sys.exit(main())
