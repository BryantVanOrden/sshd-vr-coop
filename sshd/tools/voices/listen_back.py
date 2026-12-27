"""Listens to the finished clips with a speech recognizer (openai-whisper, on the processor) and compares what it hears with the line.

  python listen_back.py [--work work/voices] [--model base.en] [--limit N] [--only zelda,fi] [--follow] [--threads 4]
  python listen_back.py --choose      after generate.py --second-takes: hears each doubted clip and its takes and keeps the best
Writes <work>/gen/breeze/heard.tsv: key, wav, time of the wav, match 0..1, words heard (game text: stays in work/). Clips listed there are not
heard again unless they are newer. `doubted()` is the rule for a clip that generate.py --second-takes makes again."""
import argparse, difflib, json, os, re, shutil, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
DOUBT = 0.6
# answers the recognizer writes one way or another: within a group they are the same sound
SAME = [set('a ah aah uh uhh er err erm um umm mm mmm hm hmm mhm eh'.split()), set('yes yeah yep yup'.split()), set('oh ooh o'.split())]
# names of the game the recognizer cannot spell; in a text of a few words nothing it writes for them says anything about the clip
NAMES = set('ghirahim demise fi zelda groose goron gorons mogma mogmas kikwi parella scaldera farore din nayru loftwing rupoor hylia hylian '
            'skyloft faron eldin lanayru impa levias bilocyte koloktos tentalus moldarach deku'.split())
ONES = ('zero one two three four five six seven eight nine ten eleven twelve thirteen fourteen fifteen sixteen seventeen eighteen nineteen').split()
TENS = '_ _ twenty thirty forty fifty sixty seventy eighty ninety'.split()


def number_words(n):
    if n < 20:
        return ONES[n]
    if n < 100:
        return TENS[n // 10] + (ONES[n % 10] if n % 10 else '')
    if n < 1000:
        return ONES[n // 100] + 'hundred' + (number_words(n % 100) if n % 100 else '')
    if n < 1000000:
        return number_words(n // 1000) + 'thousand' + (number_words(n % 1000) if n % 1000 else '')
    return str(n)


def letters(text):
    """what counts for the comparison: letters only, numbers as words ("05" is "oh five")"""
    text = re.sub(r'(?<=\d),(?=\d\d\d)', '', text.lower().replace('\u2019', "'"))
    text = re.sub(r'\d+', lambda m: ('oh' if len(m[0]) > 1 and m[0][0] == '0' else '') + number_words(int(m[0])), text)
    return re.sub(r'[^a-z0-9]', '', text)


def match(want, heard):
    """1 = every letter in order. By letters, so that `Loft wing` or `Groos` cost little and a missing or added phrase costs much."""
    a, b = letters(want), letters(heard)
    if not a or not b:
        return 1.0 if a == b else 0.0
    return difflib.SequenceMatcher(None, a, b, autojunk=False).ratio()


def score(want, heard):
    """match(), but 1 for a false alarm: the same sounds written another way, or a few words with a name of the game among them"""
    w, h = (re.findall(r"[a-z']+", t.lower()) for t in (want, heard))
    if w and h and any(set(w) <= g and set(h) <= g for g in SAME):
        return 1.0
    if heard.strip() and len(w) <= 4 and any(x.split("'")[0] in NAMES for x in w):
        return 1.0
    return match(want, heard)


def doubted(want, heard):
    return score(want, heard) < DOUBT


def load(path):
    out = {}
    if os.path.exists(path):
        with open(path, encoding='utf-8') as f:
            for line in f:
                c = line.rstrip('\n').split('\t')
                if len(c) == 5:
                    out[c[0]] = (c[1], float(c[2]), float(c[3]), c[4])
    return out


def suspects(heard, texts):
    return sorted((k for k, h in heard.items() if k in texts and doubted(texts[k], h[3])), key=lambda k: score(texts[k], heard[k][3]))


def note(out, key, path, stamp, said, want):
    with open(os.path.join(out, 'heard.tsv'), 'a', encoding='utf-8') as f:
        f.write('%s\t%s\t%.1f\t%.3f\t%s\n' % (key, os.path.basename(path), stamp, match(want, said), re.sub(r'\s+', ' ', said)))


def choose(out, jobs, hear, log=print):
    """keeps, for every clip that has all its second takes, the best of the old one and the takes -> (replaced, kept).
    `hear(path, text)` -> the words. Better: a higher score(), or the same score and the length fits where the old one did not. The pack reads the
    clip's own path, so the choice is in the next pack; the old clip stays beside the takes. Each clip is decided once (second.tsv)."""
    import generate, ttslib
    takes_out, done = os.path.join(out, 'takes'), generate.second_done(out)
    failed, replaced, kept = generate.failed_keys(takes_out), 0, 0
    for j in jobs:
        old = generate.clip_path(out, j)
        if j['key'] in done or not os.path.exists(old):
            continue
        takes = [(t, generate.clip_path(takes_out, t)) for t in generate.take_jobs(j)]
        have = [p for _, p in takes if os.path.exists(p)]
        if not (have or any(t['key'] in failed for t, _ in takes)) or any(not os.path.exists(p) and t['key'] not in failed for t, p in takes):
            continue   # (no takes for this clip, or not all made yet)

        def rank(path):
            x, rate = ttslib.read_wav(path)
            said, seconds = hear(path, j['text']), len(x) / rate
            fits = not generate.check_clip(x, rate, j['text']) and (j['budget'] is None or seconds <= j['budget'] + 0.05)
            usual = max(0.4, len(j['text'].split()) / 2.5)
            return (round(score(j['text'], said), 3), fits, -abs(seconds - usual)), said

        before, before_said = rank(old)
        ranked = sorted(((rank(p), p) for p in have), reverse=True)
        choice = 'old'
        said, value = before_said, before[0]
        if ranked and ranked[0][0][0][:2] > before[:2]:
            (best, said), path = ranked[0]
            keep = os.path.join(takes_out, j['voice'], os.path.basename(old)[:-4] + '.old.wav')
            if not os.path.exists(keep):
                shutil.copyfile(old, keep)
            shutil.copyfile(path, old + '.part')   # (a new time of writing, so the pack encodes it again)
            os.replace(old + '.part', old)
            choice, value = os.path.basename(path), best[0]
            replaced += 1
        else:
            kept += 1
        note(out, j['key'], old, os.path.getmtime(old), said, j['text'])
        with open(os.path.join(out, 'second.tsv'), 'a', encoding='utf-8') as f:
            f.write('%s\t%s\t%.3f\t%.3f\n' % (j['key'], choice, before[0], value))
        log('%s: %s (%.2f -> %.2f)' % (j['key'], 'kept the old one' if choice == 'old' else 'a new take', before[0], value))
    return replaced, kept


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--work', default='work/voices')
    ap.add_argument('--model', default='base.en')
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--only', default='')
    ap.add_argument('--threads', type=int, default=4)
    ap.add_argument('--follow', action='store_true', help='wait for more clips until <work>/END exists')
    ap.add_argument('--choose', action='store_true', help='decide between each clip and its second takes')
    a = ap.parse_args()
    os.environ['CUDA_VISIBLE_DEVICES'] = ''   # the card belongs to the voices
    import generate, ttslib
    import numpy as np
    import torch, wave, whisper
    ttslib.low_priority()
    torch.set_num_threads(a.threads)
    model = whisper.load_model(a.model, device='cpu')
    out, only = os.path.join(a.work, 'gen/breeze'), set(filter(None, a.only.split(',')))

    def hear(p, text):
        with wave.open(p) as w:
            x, rate = np.frombuffer(w.readframes(w.getnframes()), np.int16).astype(np.float32) / 32768, w.getframerate()
        m = int(len(x) * 16000 / rate)
        x = np.interp(np.arange(m) * rate / 16000, np.arange(len(x)), np.convolve(x, np.ones(2) / 2, 'same')).astype(np.float32)
        said = model.transcribe(x, language='en', fp16=False, temperature=0.0, condition_on_previous_text=False, without_timestamps=True)['text'].strip()
        if score(text, said) < DOUBT:   # it often stops at a pause: hear it again, with timestamps and its own retries
            again = model.transcribe(x, language='en', fp16=False, condition_on_previous_text=False)['text'].strip()
            said = max(said, again, key=lambda t: score(text, t))
        return said

    if a.choose:
        with open(os.path.join(a.work, 'dialogue.jsonl'), encoding='utf-8') as f:
            jobs = generate.plan([json.loads(line) for line in f], None, (), *generate.beside(f.name))[0]
        print('%d clips replaced by a take, %d kept' % choose(out, [j for j in jobs if not only or j['voice'] in only], hear))
        return 0
    rehear = True   # suspects of an earlier run get one new hearing
    path, n, t0, audio = os.path.join(out, 'heard.tsv'), 0, time.time(), 0.0
    while True:
        with open(os.path.join(a.work, 'dialogue.jsonl'), encoding='utf-8') as f:
            jobs = generate.plan([json.loads(line) for line in f], None, (), *generate.beside(f.name))[0]
        heard, new = load(path), 0
        if rehear:
            for k in suspects(heard, {j['key']: j['text'] for j in jobs}):
                del heard[k]
            rehear = False
        for j in jobs:
            p = generate.clip_path(out, j)
            if (only and j['voice'] not in only) or not os.path.exists(p):
                continue
            stamp = os.path.getmtime(p)
            if j['key'] in heard and heard[j['key']][1] >= round(stamp, 1) - 0.2 and heard[j['key']][0] == os.path.basename(p):
                continue
            said = hear(p, j['text'])
            with wave.open(p) as w:
                seconds = w.getnframes() / w.getframerate()
            heard[j['key']] = (os.path.basename(p), stamp, match(j['text'], said), said)
            note(out, j['key'], p, stamp, said, j['text'])
            n, new, audio = n + 1, new + 1, audio + seconds
            if a.limit and n >= a.limit:
                break
        if not a.follow or os.path.exists(os.path.join(a.work, 'END')) or (a.limit and n >= a.limit):
            break
        if not new:
            time.sleep(30)
    texts = {j['key']: j['text'] for j in jobs}
    bad = suspects(heard, texts)
    print('%d clips heard, %.0f s of speech in %.0f s; all so far: %d, suspects %d' % (n, audio, time.time() - t0, len(heard), len(bad)))
    for k in bad[:15]:
        print('  %.2f %s\n      line:  %s\n      heard: %s' % (heard[k][2], k, texts[k][:150], heard[k][3][:150]))
    return 0


if __name__ == '__main__':
    sys.exit(main())
