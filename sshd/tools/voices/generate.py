"""Every spoken line as a clip in its voice, and the manifest pack.py makes packs from.

  python -P sshd/tools/voices/generate.py --dry-run                  what would be made: counts per voice and part of the game; writes nothing
  ~/breeze/venv/bin/python -P sshd/tools/voices/generate.py --backend breeze --turn 60 --rest 60 [--batch 8] [--only zelda,fi] [--limit 200] [--times game.log]
  python -P sshd/tools/voices/pack.py --manifest work/voices/gen/breeze/manifest.tsv --out work/voices/packs/voices0.svp   (any time)

Order: cutscenes and main story (in game order), then Fi, then the rest. Clips are made in batches of one voice and similar length, each written
when done; a clip that exists is never made again. Every clip is checked (length for its words, not silent, not clipped, no long silence) and
retried with other seeds up to 3 times; what still fails is listed in failed.tsv and left out. Boxes that turn by themselves get a clip that fits
their time. Lines with filled-in numbers or names become parts plus number and name clips.

The real run is a small watcher that starts a worker process when it may: the lock files (locks.py) and room on the card. It
takes pc_reserve.lock for --turn <minutes> (default: a day), gives it back, and stays away --rest <minutes> (default: as long as a turn). With
--turn 0 it works only while somebody else has put that lock there for it. `touch work/voices/STOP` ends it within seconds. When another program takes VRAM, or
pc_game.lock appears, the worker ends, which frees the card, and a new one starts when it may.

Voices: only those that were picked (work/voices/cast.json, written by audition.py --pick and listen.py; only read here). Lines of every other
voice, stand-ins too, wait. Signs are read by Link and Zelda, "You got ..." boxes by the narrator; menus and tutorials are not voiced.
"""
import argparse, collections, json, os, re, signal, subprocess, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import characters, listen_back, locks, pack, ttslib, voicekeys  # noqa: E402

try:
    import numpy as np
except ImportError:
    np = None

COUNTS_PER_SECOND = 30.0   # the box timer; the game log gives the real on-screen time (--times)
PLACEHOLDER = r'\{[\w:]+\}'
VARIABLE = re.compile(r'\{(number|arg):(\d+)(?::(\d+))?\}')
NUMBER_WORDS = [str(n) for n in range(100)] + ['o%d' % n for n in range(10)] + ['h%d' % n for n in range(1, 10)] + ['thousand']


def number_text(word):
    if word == 'thousand':
        return 'thousand'
    if word[0] == 'o':
        return 'oh %s' % word[1:]
    if word[0] == 'h':
        return '%s hundred' % word[1:]
    return word


def name_key(name):
    """as voices_name() of runtime/hle/voices_core.h"""
    return ' '.join(''.join(c for c in name if 32 <= ord(c) < 127 or c in '\n\t').lower().split())


def on_screen_times(path):
    """-> {(label, page): seconds} from "[voices] LABEL page N up M ms" lines"""
    out = {}
    if path:
        with open(path, encoding='utf-8', errors='replace') as f:
            for line in f:
                m = re.search(r'\[voices\] (\S+) page (\d+) up (\d+) ms', line)
                if m:
                    out[m[1], int(m[2])] = int(m[3]) / 1000
    return out


STORY_FILES = {'100', '102', '103', '104', '150', '200', '201', '202', '203', '204', '250', '300', '301', '303', '304', '305', '350',
               '400', '401', '402', '403', '404', '405', '450', '500', '501', '502', '503'}


def priority(r):
    """(tier, chapter): 0 cutscenes and main story in the order of the game's areas, 1 Fi, 2 the rest"""
    f = r.get('file') or ''
    chapter = int(f[0]) if f[:1].isdigit() else 9
    if 'Demo' in f or f[:3] in STORY_FILES:
        return 0, chapter or 9
    if r.get('speaker') == 'Fi' or f.startswith('006'):
        return 1, 0
    return 2, chapter


def scheme_order(rules, scheme, base):
    """the place of a clip that names one kind of controls: a rule {"name", "schemes": ["touch"]} of first.json, else Touch with its line and
    the pads after everything else"""
    for i, rule in enumerate(rules):
        if scheme in rule.get('schemes', ()):
            return i - len(rules), base[1]
    return base if scheme == 'touch' else (9, base[1])


def button_jobs(jobs, buttons, first):
    """the lines that name a button, once per kind of controls (sshd/tools/prompts/make_text.py spoken_buttons.jsonl): key "<the line's key>|<scheme>",
    the same voice and time. A sign has one per reader. A line spliced from parts keeps its one general clip."""
    out = {}
    for b in buttons:
        named = '%s|p%d' % (b['label'], b['page'])
        for base in (named, named + '|link', named + '|zelda'):
            j = jobs.get(base)
            if j:
                key = '%s|%s' % (base, b['scheme'])
                out[key] = dict(j, key=key, text=b['text'], order=scheme_order(first, b['scheme'], j['order']), was=None, scheme=b['scheme'])
    return out


def wanted_first(rules, voice, file, text=None):
    """rules (work/voices/first.json): [{"name", "voices": [ids], "files": [prefixes]}, ...], the most wanted first. -> a tier below 0 for what one of them names"""
    for i, rule in enumerate(rules):
        if voice in rule.get('voices', ()) or any((file or '').startswith(f) for f in rule.get('files', ())):
            return i - len(rules), 0
    return None


def plan(rows, times=None, extra_names=(), first=(), signs=None, buttons=()):
    """-> (jobs, recipes). A job is one clip: key, voice, text, budget seconds or None, flags. A recipe joins clips for a line with values."""
    times = times or {}
    jobs, recipes, variable_voices, name_voices = {}, {}, set(), set()

    def job(key, voice, text, budget=None, standin=False, order=(1, 0), was=None):
        j = jobs.setdefault(key, dict(key=key, voice=voice, text=text, budget=budget, standin=standin, order=order, was=was))
        j['order'] = min(j['order'], order)

    names, parts_order = {name_key(n) for n in extra_names}, {}
    # labels whose text differs between files are keyed per file; their clips made before were keyed by the label alone, with the text of
    # the first spoken row: such a clip still serves the key that has this text (clip_path)
    amb, plain = voicekeys.table(rows), {}

    def before(named, key, text):
        old = key.replace(named, named.split('@')[0], 1)
        return old if '@' in named and plain.setdefault(old, text) == text else None
    for r in rows:
        label = r.get('label') or ''
        if label.startswith(('NAME_ITEM_', 'BOSS_NAME')):
            names.add(name_key(re.sub(PLACEHOLDER, '', ' '.join(r['pages']))))
    for r in rows:
        if ttslib.is_sign(r):   # read aloud by the player's own character: one clip each, the game takes the reader's (voices.c line_key)
            for i, page in enumerate(r['pages']):
                named = voicekeys.name(r['label'], r.get('file'), amb)
                text = (signs or {}).get('%s|p%d' % (named, i)) or ttslib.sign_text(page)
                if re.search('[A-Za-z]', text) and not VARIABLE.search(text):
                    for who in ('link', 'zelda'):
                        key = '%s|p%d|%s' % (named, i, who)
                        job(key, who, text, order=wanted_first(first, who, r.get('file')) or priority(r))
                        jobs[key]['how'] = ' Reading a sign aloud, clearly.'
            continue
        item = ttslib.is_item_get(r)
        if r['kind'] != 'spoken' and not item:
            continue
        voice = 'narrator' if item else characters.voice_of(r['speaker']) if r['speaker'] else r.get('standin', 'standin')
        standin = not item and not r['speaker']
        frames = r.get('page_frames') or []
        order = wanted_first(first, voice, r.get('file')) or priority(r)
        # only a box that turns on the pictures' clock limits a clip: a timed talk box is held for its voice (voices_core.h voices_hold_safe)
        own_clock = r['window'] == 30 or r['label'].startswith('Demo')
        for i, page in enumerate(r['pages']):
            text = ttslib.spoken_text(page)
            if not re.search('[A-Za-z]', re.sub(VARIABLE, '', text)):
                continue
            named = voicekeys.name(r['label'], r.get('file'), amb)
            key = '%s|p%d' % (named, i)
            budget = times.get((named, i)) if own_clock and ((i < len(frames) and frames[i]) or r['window'] == 30) else None
            if budget is None and own_clock and i < len(frames) and frames[i]:
                budget = frames[i] / COUNTS_PER_SECOND
            if not VARIABLE.search(text):
                job(key, voice, text, budget, standin, order, before(named, key, text))
                if item:
                    jobs[key]['how'] = ' A storyteller announcing a find, warm and pleased.'
                continue
            steps, at = [], 0
            for m in list(VARIABLE.finditer(text)) + [None]:
                part = text[at:m.start() if m else len(text)].strip()
                if re.search('[A-Za-z]', part):
                    pkey = 'part|%s|%016x' % (voice, pack.fnv1a(part))
                    job(pkey, voice, part, order=order)
                    steps.append('c=' + pkey)
                if m:
                    at = m.end()
                    parts_order[voice] = min(parts_order.get(voice, order), order)
                    if m[1] == 'number':
                        steps.append('n=%s=%s' % (m[2], m[3] or 0))
                        variable_voices.add(voice)
                    else:
                        steps.append('a=%s' % m[2])
                        name_voices.add(voice)
            recipes[key] = dict(key=key, voice=voice, steps=steps, standin=standin)
        for i, choice in enumerate(r['choices']):
            text = ttslib.spoken_text(choice)
            if re.search('[A-Za-z]', re.sub(VARIABLE, '', text)) and not VARIABLE.search(text):
                for who in ('link', 'zelda'):
                    named = voicekeys.name(r['label'], r.get('file'), amb)
                    key = '%s|c%d|%s' % (named, i, who)
                    job(key, who, text, order=order, was=before(named, key, text))
    for voice in sorted(variable_voices):
        for w in NUMBER_WORDS:
            job('num|%s|%s' % (voice, w), voice, number_text(w), order=min((1, 0), parts_order[voice]))
    for voice in sorted(name_voices):
        for n in sorted(names - {''}):
            job('name|%s|%s' % (voice, n), voice, n, order=min((1, 0), parts_order[voice]))
    jobs.update(button_jobs(jobs, buttons, first))
    return sorted(jobs.values(), key=lambda j: (j['order'], j['voice'], len(j['text']), j['key'])), list(recipes.values())



def beside(path):
    """the files beside dialogue.jsonl, each optional and all game text, so out of git -> (first, signs, buttons) for plan(). first.json: what is made
    first; sign_text.json: signs whose words need help to be read out ("<label>|p<page>": text); spoken_buttons.jsonl: lines that name buttons, in the
    words of each kind of controls (sshd/tools/prompts/make_text.py --install)"""
    got = []
    for name, none in (('first.json', []), ('sign_text.json', {}), ('spoken_buttons.jsonl', [])):
        try:
            with open(os.path.join(os.path.dirname(path), name), encoding='utf-8') as f:
                got.append([json.loads(line) for line in f] if name.endswith('l') else json.load(f))
        except FileNotFoundError:
            got.append(none)
    return tuple(got)


def clip_path(out, j):
    path = os.path.join(out, j['voice'], '%016x.wav' % pack.fnv1a(j['key']))
    if j.get('was') and not os.path.exists(path):   # (made under the label alone, before its file was part of the key)
        old = os.path.join(out, j['voice'], '%016x.wav' % pack.fnv1a(j['was']))
        if os.path.exists(old):
            return old
    return path


def write_manifest(out, jobs, recipes):
    lines = []
    for j in jobs:
        p = clip_path(out, j)
        if os.path.exists(p):
            lines.append('%s\t%s\t%d' % (j['key'], os.path.relpath(p, out).replace(os.sep, '/'), 1 if j['standin'] else 0))   # (packed from Windows or WSL)
    for r in recipes:
        lines.append('%s\trecipe:%s;%s\t%d' % (r['key'], r['voice'], ';'.join(r['steps']), 1 if r['standin'] else 0))
    with open(os.path.join(out, 'manifest.tsv'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines) + '\n')


def check_clip(x, rate, text):
    """x: trimmed samples -> '' or what is wrong with them"""
    words, seconds = max(1, len(text.split())), len(x) / rate
    if not len(x) or float(np.abs(x).max()) < 0.05 or float(np.sqrt(np.mean(x * x))) < 0.008:
        return 'silent'
    if seconds < max(0.2, words / (8.0 if words <= 4 else 6.0)):   # (a quick "Of course!" is 0.3 s; listen_back.py finds missing words)
        return 'too short (%.1f s for %d words)' % (seconds, words)
    if seconds > words / 1.2 + 2.0:
        return 'too long (%.1f s for %d words)' % (seconds, words)
    if float(np.mean(np.abs(x) >= 0.999)) > 0.001:
        return 'clipped'
    step = rate // 50
    quiet = longest = 0
    for i in range(0, len(x) - step, step):
        quiet = quiet + 1 if float(np.abs(x[i:i + step]).max()) < 0.012 else 0
        longest = max(longest, quiet)
    limit = 2.5 if '...' in text or '\u2026' in text else 1.5
    if longest / 50 > limit:
        return 'a silence of %.1f s' % (longest / 50)
    return ''


class Yield(Exception):
    """another program wants the card"""


class DryBatch(ttslib.DryBackend):
    """the dry backend with the batch call of backend_breeze_batch"""
    hook = staticmethod(lambda: None)
    rate = 24000

    def __init__(self, bad=None):
        super().__init__()
        self.bad, self.batches = bad or (lambda item, seed: None), []

    def reserved_mib(self):
        return 0

    def empty_cache(self):
        pass

    def batch(self, items, seed):
        self.hook()
        self.batches.append([i['text'] for i in items])
        out = []
        for item in items:
            x = self.bad(item, seed)
            if x is None:
                quick = 'quickly' in item['instruction']
                n = int(self.rate * max(0.3, len(item['text'].split()) / (3.4 if quick else 2.5)))
                x = (0.2 * np.sin(2 * np.pi * 220 * np.arange(n) / self.rate)).astype(np.float32)
            out.append((x, self.rate))
        return out


RETRIES = 3


def read_json(path, default):
    if not os.path.exists(path):
        return default
    with open(path, encoding='utf-8') as f:
        return json.load(f)


def failed_keys(out):
    path = os.path.join(out, 'failed.tsv')
    if not os.path.exists(path):
        return set()
    with open(path, encoding='utf-8') as f:
        return {line.split('\t')[0] for line in f if line.strip()}


def pending(jobs, out, cast, retry_failed=False):
    """-> (jobs still to make, in order; voices with lines but no pick yet)"""
    skip = set() if retry_failed else failed_keys(out)
    left = [j for j in jobs if j['key'] not in skip and not os.path.exists(clip_path(out, j))]
    return [j for j in left if j['voice'] in cast], sorted({j['voice'] for j in left} - set(cast))


def work_off(backend, todo, out, work, cast, batch=8, ffmpeg='ffmpeg', check=lambda: None, done=lambda: None, log=print):
    """makes the clips of `todo` with a loaded backend -> (made, failed). `check()` raises to stop; `done()` after every few batches."""
    queue = collections.deque(j for j in todo if j['voice'] in cast)   # (never a voice nobody picked)
    tries, best, made, failed, batches = collections.Counter(), {}, 0, 0, 0
    backend.hook = check
    started = time.time()
    seconds_made = 0.0

    def note(name, row):
        with open(os.path.join(out, name), 'a', encoding='utf-8') as f:
            f.write('\t'.join(str(v) for v in row) + '\n')

    def finish(j, x, rate):
        nonlocal made, seconds_made
        path = clip_path(out, j)
        ttslib.write_wav(path + '.fit.wav', x, rate)
        seconds = len(x) / rate
        if j['budget'] is not None and seconds > j['budget']:
            factor = min(seconds / j['budget'], ttslib.MAX_SPEED)
            ttslib.speed_up(path + '.fit.wav', factor, ffmpeg)
            seconds /= factor
            if seconds > j['budget'] + 0.05:
                note('over_time.tsv', (j['key'], '%.2f' % (seconds - j['budget'])))
        os.replace(path + '.fit.wav', path)
        made += 1
        seconds_made += seconds

    os.makedirs(out, exist_ok=True)
    while queue:
        check()
        first = queue[0]
        vid = first['voice']
        group = [queue.popleft()]
        while queue and len(group) < batch and queue[0]['voice'] == vid and queue[0]['order'] == first['order']:
            group.append(queue.popleft())
        ref = cast[vid]
        items = [dict(text=j.get('say', j['text']), ref_wav=os.path.join(work, ref['ref_wav']), ref_text=ref['ref_text'],
                      instruction=ttslib.direction_for(j['text']) + j.get('how', '') + (' Speak quickly.' if j['key'] in best else '')) for j in group]
        seed = (pack.fnv1a(group[0]['key']) + 1000003 * tries[group[0]['key']]) % (1 << 31)
        try:
            results = backend.batch(items, seed)
        except Exception as e:
            if type(e).__name__ != 'OutOfMemoryError':
                raise
            queue.extendleft(reversed(group))
            backend.empty_cache()
            if batch == 1:
                raise Yield('out of VRAM with one line at a time')
            batch //= 2
            log('out of VRAM: batches of %d from here' % batch)
            continue
        again = []
        for j, (x, rate) in zip(group, results):
            x = ttslib.trim(x, rate)
            why = check_clip(x, rate, j['text'])
            tries[j['key']] += 1
            if not why:
                if j['key'] not in best or len(x) < len(best[j['key']][0]):
                    best[j['key']] = (x, rate)
                short, short_rate = best[j['key']]   # (over the time: one quicker delivery first, then the tempo may make up the rest)
                fits = j['budget'] is None or len(short) / short_rate <= j['budget'] * (ttslib.MAX_SPEED if tries[j['key']] > 1 else 1)
                if fits or tries[j['key']] > RETRIES:
                    finish(j, *best.pop(j['key']))
                else:
                    again.append(j)
            elif tries[j['key']] <= RETRIES:
                again.append(j)
            elif j['key'] in best:
                finish(j, *best.pop(j['key']))
            else:
                failed += 1
                ttslib.write_wav(clip_path(out, j) + '.bad.wav', x, rate)
                note('failed.tsv', (j['key'], j['voice'], why))
                log('%s failed: %s' % (j['key'], why))
        queue.extendleft(reversed(again))
        batches += 1
        if batches % 10 == 0:
            done()
            spent = time.time() - started
            log('%d made, %d to go, %.2f s of work per second of speech' % (made, len(queue), spent / max(seconds_made, 1)))
    done()
    return made, failed


# ---- second takes of the clips the listener doubts (listen_back.py): three more, which listen_back.py --choose then compares with the old one
TAKES = 3


def take_jobs(j):
    """-> the jobs of j's takes. Their keys give other seeds and other files. A text of one or two words is also tried asked for slowly and after
    a pause (trimmed away again): whether that helps the voice is left to the listener."""
    out = [dict(j, key='%s#%d' % (j['key'], n), was=None) for n in range(1, TAKES + 1)]
    if len(j['text'].split()) <= 2:
        out[1]['how'] = ' Say it slowly and clearly.'
        out[2]['say'] = '... ' + j['text']
    return out


def second_done(out):
    path = os.path.join(out, 'second.tsv')
    if not os.path.exists(path):
        return set()
    with open(path, encoding='utf-8') as f:
        return {line.split('\t')[0] for line in f if line.strip()}


def second_jobs(jobs, out):
    """-> take jobs for the clips that are there, were heard as they are now, are doubted and have had no second takes yet"""
    heard, done, todo = listen_back.load(os.path.join(out, 'heard.tsv')), second_done(out), []
    for j in jobs:
        h, p = heard.get(j['key']), clip_path(out, j)
        if not h or j['key'] in done or not os.path.exists(p) or h[0] != os.path.basename(p) or h[1] < round(os.path.getmtime(p), 1) - 0.2:
            continue
        if listen_back.doubted(j['text'], h[3]):
            todo += take_jobs(j)
    return todo


# ---- stopping, and giving the card up
def gpu_mib():
    out = subprocess.run(['nvidia-smi', '--query-gpu=memory.total,memory.free', '--format=csv,noheader,nounits'], capture_output=True, text=True,
                         timeout=30, check=True)
    total, free = out.stdout.split('\n')[0].split(',')
    return int(total), int(free)


class Watch:
    """The worker's eyes: looks every 2 s for the STOP file and for others taking VRAM. check() raises; if nothing calls it within `grace`
    seconds (a long load) the process ends itself: every file is written whole or not at all."""
    OTHERS_GREW_MIB = 1024
    LOOKS = 5   # so many looks in a row (10 s): a long batch or a window drawn for a moment is no reason to load the model again (3 minutes)

    def __init__(self, stop_file, reserved, gpu=gpu_mib, lock=None, parent=None, make_room=lambda: None):
        self.make_room, self.tight = make_room, 0
        self.stop_file, self.reserved, self.gpu, self.base, self.why = stop_file, reserved, gpu, None, None
        self.lock, self.parent = lock, parent

    def look(self):
        if os.path.exists(self.stop_file):
            self.why = ttslib.Stop('stop file %s is there' % self.stop_file)
        elif self.parent and os.getppid() != self.parent:
            self.why = ttslib.Stop('the watcher is gone')
        elif self.lock and self.lock.refusal():
            self.why = Yield(self.lock.refusal())
        elif self.gpu:
            total, free = self.gpu()
            others = total - free - self.reserved()
            if self.base is not None and (others > self.base + self.OTHERS_GREW_MIB or free < ttslib.STOP_VRAM_MIB):
                self.tight += 1
                if self.tight >= self.LOOKS:
                    self.why = Yield('another program uses the card (%d MiB free, ours %d, others %d, at first %d)' % (free, self.reserved(), others, self.base))
            else:
                self.tight = 0

    def settle(self):
        """after the model is in: what others hold now is the normal"""
        if self.gpu:
            total, free = self.gpu()
            self.base = total - free - self.reserved()

    def check(self):
        if self.why:
            raise self.why
        if self.tight:   # (between two batches: give back what our own allocator keeps for nothing)
            self.make_room()

    def start(self, grace=15):
        def run():
            while True:
                time.sleep(2)
                try:
                    self.look()
                except (OSError, subprocess.SubprocessError):
                    continue
                if self.why:
                    time.sleep(grace)
                    os._exit(2 if isinstance(self.why, ttslib.Stop) else 3)
        threading.Thread(target=run, daemon=True).start()


def supervise(remaining, wait_for_room, spawn, stop_file, sleep=time.sleep, log=print, after=lambda: None):
    """the watcher: a worker whenever there is room, until nothing is left -> exit code. spawn() -> the worker's exit code
    (0 done, 2 stopped, 3 gave the card up, anything else a crash)"""
    crashes = 0
    while True:
        left = remaining()
        if not left:
            return 0
        wait_for_room()
        code = spawn()
        after()
        if code in (0, 2):
            return code
        if code != 3:
            crashes = crashes + 1 if remaining() >= left else 1
            log('the worker ended with %d' % code)
            if crashes >= 3:
                log('three times without progress: giving up')
                return 2
        sleep(60)
        if os.path.exists(stop_file):
            return 2


def room(gate, ready):
    """'' if the model can be loaded now"""
    why = ready()
    if why:
        return why
    vram, ram = gate.vram(), gate.ram()
    if vram < gate.need or ram < ttslib.NEED_RAM_KB:
        return '%d MiB of VRAM free (need %d), %.1f GB of RAM free (need %.1f)' % (vram, gate.need, ram / 1048576, ttslib.NEED_RAM_KB / 1048576)
    return ''


def watch_over(lock, gate, ready, command, remaining, stop_file, log, sleep=time.sleep):
    """the whole watcher: workers (`command`) while the lock and the card allow it. The lock is given back however this ends."""
    child = None

    def wait():
        said = None
        while True:
            lock.wait(gate.stopped)
            why = room(gate, ready)
            if not why:
                return
            lock.release()   # (never held while only waiting for the card)
            if why != said:
                log('waiting: ' + why)
                said = why
            sleep(60)

    def spawn():
        nonlocal child
        env = dict(os.environ, VOICES_WATCHER=str(os.getpid()), VOICES_TURN_END=str(lock.end or ''))
        if lock.mine:
            env['VOICES_LOCK_TEXT'] = lock.mine
        child = subprocess.Popen(command, env=env)
        return child.wait()

    def end(*_):
        raise ttslib.Stop('told to end')
    old = {n: signal.signal(getattr(signal, n), end) for n in ('SIGTERM', 'SIGHUP', 'SIGINT', 'SIGBREAK') if hasattr(signal, n)}
    try:
        return supervise(remaining, wait, spawn, stop_file, sleep=sleep, log=log, after=lock.release)
    finally:
        if child is not None and child.poll() is None:
            child.terminate()   # (our own child; it must be gone before the lock is)
            try:
                child.wait(timeout=30)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
        lock.release()
        for n, handler in old.items():
            signal.signal(getattr(signal, n), handler)


def report(jobs, recipes):
    per = collections.Counter(j['voice'] for j in jobs)
    kinds = collections.Counter(j['key'].split('|')[0] if j['key'].startswith(('num|', 'name|', 'part|')) else 'line' for j in jobs)
    out = ['%d clips: %d lines and replies, %d fixed parts of variable lines, %d number clips, %d name clips; %d spliced lines'
           % (len(jobs), kinds['line'], kinds['part'], kinds['num'], kinds['name'], len(recipes))]
    tiers = collections.Counter(j['order'][0] for j in jobs)
    out.append('order: %d cutscene and story, then %d of Fi, then %d others' % (tiers[0], tiers[1], tiers[2]))
    out.append('voices with number clips (%d words each): %s' % (len(NUMBER_WORDS), ', '.join(sorted({j['voice'] for j in jobs if j['key'].startswith('num|')}))))
    out.append('voices with name clips: %s' % ', '.join(sorted({j['voice'] for j in jobs if j['key'].startswith('name|')})))
    out.append('lines fitted to a time: %d; stand-in voice: %d' % (sum(j['budget'] is not None for j in jobs), sum(j['standin'] for j in jobs)))
    out += ['  %-12s %5d' % kv for kv in per.most_common()]
    for scheme in sorted({j['scheme'] for j in jobs if j.get('scheme')}):   # the lines said again with the buttons' names
        mine = [j for j in jobs if j.get('scheme') == scheme]
        voices = collections.Counter(j['voice'] for j in mine)
        words = collections.Counter()
        for j in mine:
            words[j['voice']] += len(j['text'].split())
        out.append('buttons named for %s: %d clips, %d words: %s' % (scheme, len(mine), sum(words.values()),
                   ', '.join('%s %d/%d' % (v, n, words[v]) for v, n in voices.most_common())))
    return '\n'.join(out)


def planner(path, a):
    """-> a function that gives (jobs, recipes) of dialogue.jsonl as it is now: the manifest must not keep a voice the extractor has changed since"""
    seen = [None, None]

    def current():
        stamp = os.stat(path).st_mtime_ns
        if stamp != seen[0]:
            with open(path, encoding='utf-8') as f:
                rows = [json.loads(line) for line in f]
            extra = open(a.names, encoding='utf-8').read().split('\n') if a.names else []
            first, signs, buttons = beside(path)
            jobs, recipes = plan(rows, on_screen_times(a.times), extra, first, signs, buttons)
            if a.only:
                jobs = [j for j in jobs if j['voice'] in a.only.split(',')]
                recipes = [r for r in recipes if r['voice'] in a.only.split(',')]
            seen[:] = stamp, (jobs, recipes)
        return seen[1]
    return current


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    ap = argparse.ArgumentParser()
    ap.add_argument('--backend', choices=['dry', 'breeze'], default='dry')
    ap.add_argument('--model-dir', default=os.path.expanduser('~/breeze/model'))
    ap.add_argument('--repo', default=os.path.expanduser('~/breeze/code/breeze-tts-main'))
    ap.add_argument('--work', default='work/voices')
    ap.add_argument('--ffmpeg', default='ffmpeg')
    ap.add_argument('--batch', type=int, default=8)
    ap.add_argument('--dry-run', action='store_true', help='print the plan and write nothing')
    ap.add_argument('--only', help='voice ids, comma separated')
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--times', help='a game log with the voices on')
    ap.add_argument('--names', help='more names that can be filled into lines, one per line')
    ap.add_argument('--turn', type=float, default=1440, help='take pc_reserve.lock for this many minutes at a time (0: only while somebody else has put ours there)')
    ap.add_argument('--rest', type=float, help='minutes to stay away between turns (default: --turn)')
    ap.add_argument('--lock-dir', default=locks.default_dir())
    ap.add_argument('--retry-failed', action='store_true')
    ap.add_argument('--second-takes', action='store_true', help='instead of new lines: 3 takes of each clip the listener doubts, into gen/<backend>/takes')
    ap.add_argument('--worker', action='store_true', help=argparse.SUPPRESS)
    a = ap.parse_args(argv)
    try:
        work = ttslib.work_dir(a.work)
        current = planner(os.path.join(work, 'dialogue.jsonl'), a)
        jobs, recipes = current()
        if a.dry_run:
            print(report(jobs, recipes))
            return 0
        out = os.path.join(work, 'gen', a.backend)
        os.makedirs(out, exist_ok=True)
        stop_file = os.path.join(work, 'STOP')
        cast = read_json(os.path.join(work, 'cast.json'), {})

        def log(msg):
            line = time.strftime('%H:%M:%S ') + str(msg)
            print(line, flush=True)
            with open(os.path.join(out, 'generate.log'), 'a', encoding='utf-8') as f:
                f.write(line + '\n')

        target = os.path.join(out, 'takes') if a.second_takes else out
        os.makedirs(target, exist_ok=True)

        def todo():
            if a.second_takes:
                takes = second_jobs(jobs, out)
                return pending(takes[:a.limit * TAKES] if a.limit else takes, target, cast)
            left, unpicked = pending(jobs, out, cast)
            if a.limit:   # the first N clips of the plan, however often this is run
                first = {j['key'] for j in jobs[:a.limit]}
                left = [j for j in left if j['key'] in first]
            return left, unpicked

        if a.retry_failed and not a.worker and os.path.exists(os.path.join(out, 'failed.tsv')):
            os.replace(os.path.join(out, 'failed.tsv'), os.path.join(out, 'failed.old.tsv'))

        ttslib.low_priority()
        left, unpicked = todo()
        if unpicked:
            log('waiting for a pick (audition.py, listen.py): ' + ', '.join(unpicked))
        if a.backend == 'breeze' and not a.worker:
            import backend_breeze_batch
            probe = backend_breeze_batch.BreezeBatch(a.model_dir, a.repo, a.batch)
            if not a.lock_dir:
                raise ttslib.Stop('no lock folder (--lock-dir): cannot tell whether the PC is free')
            gate = ttslib.Gate(probe.need_mib, stop_file, log=log)
            lock = locks.PcLock(a.lock_dir, a.turn, a.rest, log=log)
            worker = [sys.executable, '-P', os.path.abspath(__file__)] + [x for x in argv if x != '--retry-failed'] + ['--worker']
            code = watch_over(lock, gate, probe.missing, worker, lambda: len(todo()[0]), stop_file, log)
            write_manifest(out, *current())
            log('ended: %d clips still to make, %d failed' % (len(todo()[0]), len(failed_keys(target))))
            return code
        os.environ['HF_HUB_OFFLINE'] = os.environ['TRANSFORMERS_OFFLINE'] = '1'
        if a.backend == 'breeze':
            import backend_breeze_batch
            backend = backend_breeze_batch.BreezeBatch(a.model_dir, a.repo, a.batch)
        else:
            backend = DryBatch()
        lock = None
        if a.backend == 'breeze':   # (the watcher holds the lock; the worker only looks)
            lock = locks.PcLock(a.lock_dir or '', mine=os.environ.get('VOICES_LOCK_TEXT'), turn_end=float(os.environ.get('VOICES_TURN_END') or 0) or None)
        watch = Watch(stop_file, backend.reserved_mib, gpu_mib if a.backend == 'breeze' else None, lock,
                      int(os.environ.get('VOICES_WATCHER') or 0) or None, make_room=backend.empty_cache)
        watch.look()
        watch.check()
        made = failed = 0
        if left:
            watch.start()
            backend.load()
            watch.settle()
            try:
                made, failed = work_off(backend, left, target, work, cast, a.batch, a.ffmpeg, watch.check, lambda: write_manifest(out, *current()), log)
            finally:
                write_manifest(out, *current())
        else:
            write_manifest(out, *current())
        log('%d clips made, %d failed (failed.tsv)' % (made, failed))
    except ttslib.Stop as e:
        print(time.strftime('%H:%M:%S'), e, flush=True)
        return 2
    except Yield as e:
        log('giving the card up: %s' % e)
        return 3
    return 0


if __name__ == '__main__':
    sys.exit(main())
