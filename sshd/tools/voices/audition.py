"""Three designed takes per character, two lines each, to pick from; the pick becomes that voice's reference.

In WSL, from the repository:
  ~/breeze/venv/bin/python -P sshd/tools/voices/audition.py --backend breeze        (waits for room on the card; resumes; work/voices/STOP ends it)
  python -P sshd/tools/voices/audition.py --pick zelda 2                            (writes work/voices/cast.json)

work/voices/audition/<character>_<take>_1.wav is a voice designed from the description; _2.wav is the second line directed in that same voice
(with _1 as the reference), to hear whether it stays one voice. index.json there has the seed, seconds of audio and of work and the peak VRAM of
each. The lines are the character's own, from work/voices/dialogue.jsonl (extract.py). Without --backend: a dry run with tones, no model.
"""
import argparse, json, os, re, sys, time, wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import characters, ttslib  # noqa: E402

TAKES = 3


def typical_lines(rows, vid):
    """two of this character's lines of ordinary length, from different messages (Link only ever speaks reply options)"""
    names = characters.VOICES[vid][0]
    found = []
    for r in rows:
        if r['kind'] != 'spoken':
            continue
        if not r['speaker'] and r.get('standin', 'standin') == vid:
            texts = r['pages']
        elif vid == 'link':
            texts = r['choices']
        elif r['speaker'] in names and r.get('source') in ('game', 'window', 'rule', 'actor'):
            texts = r['pages']
        else:
            continue
        for t in texts:
            if '{' not in t and re.search('[A-Za-z]', t):
                found.append((ttslib.spoken_text(t), r['label']))
    low, high = (6, 16) if vid == 'link' else (10, 22)
    found = list({t: (t, label) for t, label in found}.values())
    ok = sorted({(t, label) for t, label in found if low <= len(t.split()) <= high and t[-1] in '.!?'}, key=lambda x: x[1])
    if len(ok) < 2:
        ok = sorted(found, key=lambda x: -len(x[0].split()))[:4]
    if len(ok) < 2:
        raise ttslib.Stop('fewer than two lines for %s in dialogue.jsonl' % vid)
    return ok[len(ok) // 3][0], ok[2 * len(ok) // 3][0]


def pages_of(rows, vid):
    """how much this voice has to say"""
    if vid == 'link':
        return sum(len(r['choices']) for r in rows if r['kind'] == 'spoken')
    return sum(len(r['pages']) for r in rows if r['kind'] == 'spoken' and (characters.voice_of(r['speaker']) if r['speaker'] else r.get('standin', 'standin')) == vid)


def seconds_of(path):
    with wave.open(path, 'rb') as w:
        return w.getnframes() / w.getframerate()


def run(backend, gate, out, rows, voices, takes=TAKES, log=print):
    """-> clips made (those there already are kept). The model is loaded once."""
    os.makedirs(out, exist_ok=True)
    index_path = os.path.join(out, 'index.json')
    index = json.load(open(index_path, encoding='utf-8')) if os.path.exists(index_path) else {'clips': {}}
    jobs = []
    for vid in sorted(voices, key=lambda v: -pages_of(rows, v)):
        try:
            lines = typical_lines(rows, vid)
        except ttslib.Stop as e:
            log('skipped: %s' % e)
            continue
        for take in range(1, takes + 1):
            for n in (1, 2):
                name = '%s_%d_%d.wav' % (vid, take, n)
                if name not in index['clips'] or not os.path.exists(os.path.join(out, name)):
                    jobs.append((vid, take, n, name, lines))
    if not jobs:
        return 0
    gate.before_load(backend.missing)
    started = time.time()
    log('loading the model')
    backend.load()
    index['load_seconds'] = round(time.time() - started, 1)
    backend_name = backend.name
    made = 0
    try:
        for vid, take, n, name, lines in jobs:
            gate.check()
            path = os.path.join(out, name)
            desc = characters.VOICES[vid][1]
            seed = take * 1000 + 17   # a different seed per take
            instruction = desc if n == 1 else ttslib.direction_for(lines[1])
            started = time.time()
            if n == 1:
                backend.design(instruction, lines[0], seed, path)
            else:
                backend.speak(os.path.join(out, '%s_%d_1.wav' % (vid, take)), lines[0], instruction, lines[1], seed, path)
            work = time.time() - started
            index['clips'][name] = dict(character=vid, take=take, line=n, backend=backend_name, seed=seed, description=desc, instruction=instruction,
                                        text=lines[n - 1], seconds_audio=round(seconds_of(path), 2), seconds_work=round(work, 2),
                                        peak_vram_mib=backend.peak_vram_mib())
            with open(index_path + '.part', 'w', encoding='utf-8') as f:
                json.dump(index, f, indent=1)
            os.replace(index_path + '.part', index_path)
            made += 1
            c = index['clips'][name]
            log('%s: %.1f s of audio in %.1f s (%d/%d)' % (name, c['seconds_audio'], c['seconds_work'], made, len(jobs)))
    finally:
        backend.close()
    total = index['clips'].values()
    audio, work = sum(c['seconds_audio'] for c in total), sum(c['seconds_work'] for c in total)
    if audio:
        index['work_per_audio_second'] = round(work / audio, 2)
        index['hours_for_15_9_hours_of_speech'] = round(15.9 * work / audio, 1)
        with open(index_path, 'w', encoding='utf-8') as f:
            json.dump(index, f, indent=1)
        log('%.2f s of work per second of speech: about %.1f hours for 15.9 hours' % (work / audio, 15.9 * work / audio))
    return made


def pick(work, vid, take):
    out = os.path.join(work, 'audition')
    name = '%s_%d_1.wav' % (vid, take)
    with open(os.path.join(out, 'index.json'), encoding='utf-8') as f:
        clip = json.load(f)['clips'].get(name)
    if not clip or not os.path.exists(os.path.join(out, name)):
        raise ttslib.Stop('no such take: ' + name)
    path = os.path.join(work, 'cast.json')
    cast = json.load(open(path, encoding='utf-8')) if os.path.exists(path) else {}
    cast[vid] = {'ref_wav': 'audition/' + name, 'ref_text': clip['text'], 'backend': clip['backend'], 'seed': clip['seed']}
    with open(path, 'w', encoding='utf-8') as f:
        json.dump(cast, f, indent=1)


def main(argv=None):
    ap = argparse.ArgumentParser()
    ttslib.common_args(ap)
    ap.add_argument('--voices', default=','.join(characters.AUDITION))
    ap.add_argument('--pick', nargs=2, metavar=('VOICE', 'TAKE'))
    a = ap.parse_args(argv)
    try:
        work = ttslib.work_dir(a.work)
        if a.pick:
            pick(work, a.pick[0], int(a.pick[1]))
            return 0
        jsonl = os.path.join(work, 'dialogue.jsonl')
        if not os.path.exists(jsonl):
            raise ttslib.Stop('no %s: run extract.py first' % jsonl)
        with open(jsonl, encoding='utf-8') as f:
            rows = [json.loads(line) for line in f]
        out = os.path.join(work, 'audition' if a.backend != 'dry' else 'audition-dry')
        os.makedirs(out, exist_ok=True)

        def log(msg):
            line = time.strftime('%H:%M:%S ') + str(msg)
            print(line, flush=True)
            with open(os.path.join(out, 'audition.log'), 'a', encoding='utf-8') as f:
                f.write(line + '\n')
        ttslib.low_priority()
        stop_file = os.path.join(work, 'STOP')
        gate = ttslib.Gate(0, stop_file, log=log)
        backend = ttslib.make_backend(a, lambda: gate.check())
        gate.need = backend.need_mib
        try:
            log('%d clips made' % run(backend, gate, out, rows, a.voices.split(','), log=log))
        except ttslib.Stop as e:
            log(e)
            return 2
    except ttslib.Stop as e:
        print(e)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
