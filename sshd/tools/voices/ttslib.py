"""What audition.py and generate.py share: the VRAM gate, low priority, wav work, the text that is spoken, and the dry-run backend."""
import os, re, subprocess, sys, time, wave

try:
    import numpy as np
except ImportError:   # (a venv still installing: the audition waits for it before it needs any of this)
    np = None


class Stop(Exception):
    """the run ends here and can be resumed"""


def low_priority():
    if os.name == 'nt':
        import ctypes
        k = ctypes.windll.kernel32
        k.GetCurrentProcess.restype = ctypes.c_void_p
        k.SetPriorityClass(ctypes.c_void_p(k.GetCurrentProcess()), 0x4000)  # below normal
    else:
        os.nice(10)


NEED_VRAM_MIB = 8704            # 8.5 GB free before the model is loaded
NEED_RAM_KB = 9 * 1024 * 1024 // 2   # 4.5 GB free RAM, Windows' number (the run needs about 3; keep Linux' file cache small beside it)
STOP_VRAM_MIB = 300             # stop if the card has less than this free while running
WINDOWS_CAT = '/mnt/c/Program Files/Git/usr/bin/cat.exe'


def free_vram_mib():
    out = subprocess.run(['nvidia-smi', '--query-gpu=memory.free', '--format=csv,noheader,nounits'], capture_output=True, text=True, timeout=30, check=True)
    return int(out.stdout.split()[0])


def free_ram_kb():
    """Windows' free memory. Inside WSL /proc/meminfo is the virtual machine's, so Git Bash's cat reads the Windows one."""
    if os.path.exists(WINDOWS_CAT):
        text = subprocess.run([WINDOWS_CAT, '/proc/meminfo'], capture_output=True, text=True, timeout=30, check=True).stdout
    elif os.path.exists('/proc/meminfo'):
        with open('/proc/meminfo') as f:
            text = f.read()
    else:
        import ctypes

        class Status(ctypes.Structure):
            _fields_ = [('length', ctypes.c_ulong), ('load', ctypes.c_ulong)] + [(n, ctypes.c_ulonglong) for n in 'total free t2 f2 t3 f3 f4'.split()]
        st = Status(length=ctypes.sizeof(Status))
        ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(st))
        return st.free // 1024
    return int(re.search(r'MemFree:\s+(\d+)', text)[1])


class Gate:
    """Waits for room before the model is loaded; stops the run when the card is nearly full or a STOP file appears."""

    def __init__(self, need_mib, stop_file, vram=free_vram_mib, ram=free_ram_kb, sleep=time.sleep, log=print):
        self.need, self.stop_file, self.vram, self.ram, self.sleep, self.log = need_mib, stop_file, vram, ram, sleep, log

    def stopped(self):
        if os.path.exists(self.stop_file):
            raise Stop('stop file %s is there' % self.stop_file)

    def before_load(self, ready=lambda: ''):
        """`ready()` -> '' or why the run cannot start yet (files still arriving)"""
        waited = 0
        while self.need:
            self.stopped()
            why = ready()
            vram, ram = self.vram(), self.ram()
            if not why and vram >= self.need and ram >= NEED_RAM_KB:
                return
            if waited % 10 == 0:   # (once in five minutes)
                self.log('waiting: %d MiB of VRAM free (need %d), %.1f GB of RAM free (need %.1f)%s'
                         % (vram, self.need, ram / 1048576, NEED_RAM_KB / 1048576, ', ' + why if why else ''))
            waited += 1
            self.sleep(30)

    def check(self):
        self.stopped()
        if self.need:
            free = self.vram()
            if free < STOP_VRAM_MIB:
                raise Stop('only %d MiB of VRAM free: stopping (run again to go on)' % free)


def read_wav(path):
    with wave.open(path, 'rb') as w:
        assert w.getsampwidth() == 2, '16 bit wav expected: ' + path
        x = np.frombuffer(w.readframes(w.getnframes()), '<i2').astype(np.float32) / 32768
        if w.getnchannels() > 1:
            x = x.reshape(-1, w.getnchannels()).mean(1)
        return x, w.getframerate()


def write_wav(path, x, rate):
    """atomically: a half-written file would look finished to the next run"""
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with wave.open(path + '.part', 'wb') as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes((np.clip(x, -1, 1) * 32767).astype('<i2').tobytes())
    os.replace(path + '.part', path)


def trim(x, rate, keep=0.02):
    """no silence before the voice (it must not start late) or after it; 3 ms ramps so joined parts do not click"""
    loud = np.nonzero(np.abs(x) > 0.006)[0]
    if not len(loud):
        return x[:0]
    pad = int(rate * keep)
    x = x[max(0, loud[0] - pad // 4):loud[-1] + pad].copy()
    n = min(int(rate * 0.003), len(x) // 2)
    if n:
        x[:n] *= np.linspace(0, 1, n)
        x[-n:] *= np.linspace(1, 0, n)
    return x


def speed_up(path, factor, ffmpeg):
    tmp = path + '.fast.wav'
    subprocess.run([ffmpeg, '-v', 'error', '-threads', '1', '-y', '-i', path, '-af', 'atempo=%.4f' % factor, '-c:a', 'pcm_s16le', tmp], check=True, timeout=60)
    os.replace(tmp, path)


MAX_SPEED = 1.2


def render(speak, direction, budget, out, ffmpeg, takes=3):
    """speak(direction, seed, path) -> one finished clip at `out` that fits `budget` seconds (None: any length) if anything does.
    -> (seconds, seconds over the budget)"""
    best = None
    for take in range(takes):
        tmp = '%s.take%d.wav' % (out, take)
        speak(direction if not take else direction + ' Speak quickly.', 1000 + take, tmp)
        x, rate = read_wav(tmp)
        os.remove(tmp)
        x = trim(x, rate)
        if best is None or len(x) < len(best[0]):
            best = (x, rate)
        if budget is None or len(x) / rate <= budget * (MAX_SPEED if take else 1):   # (a quicker delivery before any tempo change)
            break
    x, rate = best
    tmp = out + '.fit.wav'
    write_wav(tmp, x, rate)
    if budget is not None and len(x) / rate > budget:
        speed_up(tmp, min(len(x) / rate / budget, MAX_SPEED), ffmpeg)
        x, rate = read_wav(tmp)
    os.replace(tmp, out)
    seconds = len(x) / rate
    return seconds, max(0.0, seconds - budget) if budget is not None else 0.0


# ---- the words that are spoken
def spoken_text(page):
    """the player's name is left out where the sentence stands without it, else "Link"; button pictures become "the button\""""
    t = page
    t = re.sub(r'\bMaster \{player\}', 'Master', t)
    t = re.sub(r',\s*\{player\}(?=\s*(?:[,.!?;:…]|$))', '', t)                  # "Thanks, {player}!"
    t = re.sub(r'(^|[.!?…]["\']?\s+)\{player\}\s*(?:[,!]|\.\.\.|…)\s*(\w)', lambda m: m[1] + m[2].upper(), t)   # "{player}, look!"
    t = t.replace('{player}', 'Link')
    t = re.sub(r'\bmarked with \{button\}', 'marked', t)   # (a picture on the map, no button)
    t = re.sub(r'\{button\}\s*(?=[Bb]utton)', '', t)
    t = t.replace('{button}', 'the button')
    t = re.sub(r'\b([Tt]he) the button', r'\1 button', t)
    return ' '.join(t.split())


def is_sign(row):
    """a sign, a stone tablet or a door plate: the player's own character reads it aloud (window types 6-8; 22 are the door plates, and the shop menus' titles)"""
    return row['kind'] == 'sign' and row['window'] in (6, 7, 8) or row['window'] == 22 and re.match(r'(KAN|DS_5\d)_', row['label'] or '') is not None


def is_item_get(row):
    """the box that tells what was just got (window type 5): the narrator says it. Names and descriptions in the Gear screen are not said"""
    return row['kind'] == 'item' and row['window'] == 5


def sign_text(page):
    """a sign as somebody would read it out: no arrows at its ends, compass letters as words, the signature as its own sentence"""
    t = re.sub(r'^\s*(\{button\}\s*)+|(\s*\{button\})+\s*$', '', page)
    for letter, word in zip('NESW', ('North', 'East', 'South', 'West')):
        t = re.sub(r'(?:(?<=\s)|^)%s:' % letter, '. %s:' % word, t)
    t = re.sub(r'([.!?]?)\s+[-\u2014](?=[A-Z][\w\' ]*$)', lambda m: (m[1] or '.') + ' ', t)
    return re.sub(r'\s+\.', '.', spoken_text(t.replace(' & ', ' and ')))


def direction_for(text):
    """a line's delivery, from its punctuation (the only hint in the text itself)"""
    if text.count('!') >= 2:
        return 'Very animated and forceful.'
    if '!' in text:
        return 'With energy.'
    if '...' in text or '…' in text:
        return 'Hesitant, with pauses.'
    if text.rstrip('"\' ').endswith('?'):
        return 'Questioning.'
    return 'Natural and conversational.'


class DryBackend:
    """No model: a tone as long as the words would take, shorter when asked to speak quickly. For tests and for seeing what a run would do."""
    name, need_mib = 'dry', 0

    def __init__(self, **_):
        self.calls = []

    def missing(self):
        return ''

    def load(self):
        pass

    def close(self):
        pass

    def peak_vram_mib(self):
        return 0

    def _tone(self, text, quick, out):
        rate = 24000
        n = int(rate * max(0.3, len(text.split()) / (3.4 if quick else 2.5)))
        x = 0.2 * np.sin(2 * np.pi * 220 * np.arange(n) / rate)
        write_wav(out, np.concatenate([np.zeros(rate // 5), x, np.zeros(rate // 5)]).astype(np.float32), rate)

    def design(self, description, text, seed, out):
        self.calls.append(('design', description, text))
        self._tone(text, False, out)

    def speak(self, ref_wav, ref_text, direction, text, seed, out):
        self.calls.append(('speak', direction, text))
        self._tone(text, 'quickly' in direction, out)


def make_backend(args, gate_check=lambda: None):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    if args.backend == 'dry':
        return DryBackend()
    if not args.model_dir or not os.path.isdir(args.model_dir):
        raise Stop('--model-dir must be the downloaded model folder (nothing is fetched by these tools)')
    os.environ['HF_HUB_OFFLINE'] = os.environ['TRANSFORMERS_OFFLINE'] = '1'
    import backend_breeze
    return backend_breeze.Breeze(args.model_dir, args.repo, gate_check)


def common_args(ap):
    ap.add_argument('--backend', choices=['dry', 'breeze'], default='dry')
    ap.add_argument('--model-dir', default=os.path.expanduser('~/breeze/model'))
    ap.add_argument('--repo', default=os.path.expanduser('~/breeze/code/breeze-tts-main'), help='breeze: its source folder')
    ap.add_argument('--work', default='work/voices', help='output folder; must be the ignored work folder')
    ap.add_argument('--ffmpeg', default='ffmpeg')


def work_dir(path):
    full = os.path.abspath(path)
    if 'work' not in full.replace('\\', '/').split('/'):
        raise Stop('output is game audio: --work must be inside the ignored work/ folder, not ' + full)
    os.makedirs(full, exist_ok=True)
    return full
