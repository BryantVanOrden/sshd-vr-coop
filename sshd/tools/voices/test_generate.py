"""generate.py and pack.py without a model: python -P sshd/tools/voices/test_generate.py [C compiler]  (made-up lines; needs numpy and ffmpeg).
With a C compiler (clang), the pack is also read with the game's own code, runtime/hle/voices_core.h."""
import json, os, struct, subprocess, sys, tempfile

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import generate, listen_back, locks, pack, ttslib, voicekeys  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..', '..', '..')
checks = [0, 0]


def check(x, what=''):
    checks[0] += 1
    if not x:
        checks[1] += 1
        print('FAIL line', sys._getframe(1).f_lineno, what)


def row(label, speaker, pages, file, choices=(), window=1, **kw):
    return dict(kind='spoken', speaker=speaker, source='rule', label=label, window=window, file=file, pages=pages, choices=list(choices), **kw)


ROWS = [
    row('T_OTHER', 'Mogma', ['A made up line for a side character, somewhere else.'], '117-Pumpkin'),
    row('T_FI', 'Fi', ['You have found {number:0} of the {arg:1} made up things today.'], '006-1KenseiNormal'),
    row('T_DEMO', 'Zelda', ['A made up cutscene line that has to fit.'], '299-Demo', page_frames=[60], window=30),
    row('Demo_T', 'Zelda', ['Another made up cutscene line.'], '299-Demo', page_frames=[45]),
    row('T_TALK', 'Zelda', ['A made up timed talk line that is waited for.'], '117-Pumpkin', page_frames=[30]),
    row('T_STORY', '', ['Somebody unknown says a made up thing here.', 'And then says another made up thing after it.'], '200-Forest',
        choices=['Yes, I will.']),
    dict(row('NAME_ITEM_01', '', ['Wooden Widget'], '003-ItemGet'), kind='item'),
]


def test_plan():
    jobs, recipes = generate.plan(ROWS)
    keys = [j['key'] for j in jobs]
    check(len(recipes) == 1 and recipes[0]['key'] == 'T_FI|p0')
    check([s[0] for s in recipes[0]['steps']] == ['c', 'n', 'c', 'a', 'c'], recipes[0]['steps'])
    check('num|fi|h9' in keys and 'name|fi|wooden widget' in keys)
    check(keys.index('T_STORY|p0') < keys.index('T_DEMO|p0'), 'game order: area 2 before area 2 is by voice, both before Fi')
    check(max(keys.index(k) for k in ('T_DEMO|p0', 'T_STORY|p0', 'T_STORY|c0|zelda')) < keys.index('num|fi|1') < keys.index('T_OTHER|p0'))
    check(next(j for j in jobs if j['key'] == 'T_DEMO|p0')['budget'] == 2.0)
    check(next(j for j in jobs if j['key'] == 'Demo_T|p0')['budget'] == 1.5, 'a cutscene talk box by its label')
    check(next(j for j in jobs if j['key'] == 'T_TALK|p0')['budget'] is None, 'a talk box is held, its clip is not squeezed')
    check(next(j for j in jobs if j['key'] == 'T_STORY|p0')['standin'])
    return jobs, recipes


def test_files(tmp):
    """a label that two files have with different text"""
    rows = [row('T_TWICE', 'Fi', ['A made up line of the first file.'], '401-DesertD2', choices=['Yes.']),
            row('T_TWICE', 'Zelda', ['Another made up line, of the second file.'], '402-DesertF2', choices=['Yes.']),
            row('T_SAME', 'Fi', ['The same made up line.'], '401-DesertD2'), row('T_SAME', 'Fi', ['The same made up line.'], '402-DesertF2')]
    amb = voicekeys.table(rows)
    check(amb == {'T_TWICE': {'401-DesertD2': '401-DesertD2', '402-DesertF2': '402-DesertF2'}}, amb)
    check(voicekeys.name('T_SAME', '402-DesertF2', amb) == 'T_SAME')
    jobs = {j['key']: j for j in generate.plan(rows)[0]}
    check({'T_TWICE@401|p0', 'T_TWICE@402|p0', 'T_TWICE@401|c0|link', 'T_TWICE@402|c0|link', 'T_SAME|p0'} <= set(jobs), sorted(jobs))
    check('T_TWICE|p0' not in jobs and jobs['T_SAME|p0']['was'] is None)
    check(jobs['T_TWICE@401|p0']['was'] == 'T_TWICE|p0' and jobs['T_TWICE@402|p0']['was'] is None, 'the old clip had the first file\'s text')
    check(jobs['T_TWICE@402|c0|link']['was'] == 'T_TWICE|c0|link', 'the same reply in both')
    # a clip made under the label alone serves the file whose text it says, and only that one
    out = os.path.join(tmp, 'gen', 'files')
    os.makedirs(os.path.join(out, 'fi'))
    old = os.path.join(out, 'fi', '%016x.wav' % pack.fnv1a('T_TWICE|p0'))
    open(old, 'wb').close()
    left = [j['key'] for j in generate.pending(list(jobs.values()), out, {v: 1 for v in ('fi', 'zelda', 'link')})[0]]
    check('T_TWICE@401|p0' not in left and 'T_TWICE@402|p0' in left, left)
    generate.write_manifest(out, list(jobs.values()), [])
    with open(os.path.join(out, 'manifest.tsv'), encoding='utf-8') as f:
        check(f.read().split() == ['T_TWICE@401|p0', 'fi/' + os.path.basename(old), '0'])


def test_second_takes(tmp):
    d = listen_back.doubted
    check(not d('Ah.', 'Mm.') and not d('1 hundred', '100.') and not d('oh 5', '05.') and not d('About 1,000!', 'About a thousand.'))
    check(not d('Ghirahim!', 'Get him.') and d('Ghirahim!', '') and d("I'll pass.", 'Now pass.') and d('Cubes?', 'Coops.'))
    check(d('A made up line that was cut off after its first word.', 'A.'))
    out, work = os.path.join(tmp, 'gen', 'again'), tmp
    jobs = [j for j in generate.plan([row('T_A', 'Zelda', ['Pass.'], '117-Pumpkin'), row('T_B', 'Zelda', ['Fine.'], '117-Pumpkin'),
                                      row('T_C', 'Zelda', ['Nope.'], '117-Pumpkin')])[0]]
    cast = {'zelda': {'ref_wav': 'ref.wav', 'ref_text': 'made up'}}
    check(generate.work_off(generate.DryBatch(), jobs, out, work, cast, log=lambda m: None) == (3, 0))
    said = {'T_A|p0': 'Coops.', 'T_B|p0': 'Fine.', 'T_C|p0': 'Soap.'}
    path = {j['key']: generate.clip_path(out, j) for j in jobs}
    for j in jobs:
        listen_back.note(out, j['key'], path[j['key']], os.path.getmtime(path[j['key']]), said[j['key']], j['text'])
    takes = generate.second_jobs(jobs, out)
    check(sorted(t['key'] for t in takes) == ['%s|p0#%d' % (k, n) for k in ('T_A', 'T_C') for n in (1, 2, 3)], [t['key'] for t in takes])
    before = {k: open(p, 'rb').read() for k, p in path.items()}
    check(listen_back.choose(out, jobs, lambda p, t: '', log=lambda m: None) == (0, 0), 'no takes yet, nothing decided')
    backend = generate.DryBatch()
    check(generate.work_off(backend, takes, os.path.join(out, 'takes'), work, cast, log=lambda m: None) == (6, 0))
    check('... Pass.' in [t for b in backend.batches for t in b])
    check({k: open(p, 'rb').read() for k, p in path.items()} == before, 'making takes changes no clip')
    second = {generate.clip_path(os.path.join(out, 'takes'), t): t for t in takes}

    def hear(p, text):   # (the second take of T_A is heard right, nothing of T_C is better than what there is)
        t = second.get(p)
        return 'Pass.' if t and t['key'] == 'T_A|p0#2' else 'Coops.' if 'Pass' in text else 'Soap.'
    check(listen_back.choose(out, jobs, hear, log=lambda m: None) == (1, 1))
    good = generate.clip_path(os.path.join(out, 'takes'), generate.take_jobs(next(j for j in jobs if j['key'] == 'T_A|p0'))[1])
    check(open(path['T_A|p0'], 'rb').read() == open(good, 'rb').read() and open(path['T_C|p0'], 'rb').read() == before['T_C|p0'])
    check(open(os.path.join(out, 'takes', 'zelda', os.path.basename(path['T_A|p0'])[:-4] + '.old.wav'), 'rb').read() == before['T_A|p0'])
    check(generate.second_done(out) == {'T_A|p0', 'T_C|p0'} and generate.second_jobs(jobs, out) == [], 'second takes only once')
    check(listen_back.choose(out, jobs, hear, log=lambda m: None) == (0, 0))


def test_clip_checks():
    rate = 24000
    tone = (0.2 * np.sin(np.arange(rate * 2) / 10)).astype(np.float32)
    c = generate.check_clip
    check(c(tone, rate, 'one two three four five') == '')
    check(c(tone * 0, rate, 'one two') == 'silent')
    check(c(tone[:2000], rate, 'one two three four five six').startswith('too short'))
    check(c(np.tile(tone, 6), rate, 'one two').startswith('too long'))
    check(c(np.clip(tone * 20, -1, 1), rate, 'one two three four') == 'clipped')
    gap = np.concatenate([tone[:rate], tone[:rate * 2] * 0, tone[:rate]])
    check(c(gap, rate, ' '.join(['word'] * 8)).startswith('a silence'))


def test_run(tmp, jobs, recipes):
    work, out = tmp, os.path.join(tmp, 'gen', 'dry')
    bad = lambda item, seed: np.zeros(24000, np.float32) if 'side character' in item['text'] else None
    backend = generate.DryBatch(bad)
    left, unpicked = generate.pending(jobs, out, {})
    check(unpicked == sorted({j['voice'] for j in jobs}) and not left, 'nothing is made without a pick')
    cast = {v: {'ref_wav': 'ref.wav', 'ref_text': 'made up'} for v in unpicked}
    some = generate.pending(jobs, out, {'fi': cast['fi']})[0]
    check(some and {j['voice'] for j in some} == {'fi'}, 'only the picked voice')
    none = generate.DryBatch()
    check(generate.work_off(none, jobs, out, work, {}, log=lambda m: None) == (0, 0) and not none.batches, 'no voice is designed here')
    left = generate.pending(jobs, out, cast)[0]
    check(len(left) == len(jobs))
    # stopped in the middle, then gone on with
    n = [0]

    def stop():
        n[0] += 1
        if n[0] > 4:
            raise ttslib.Stop('test')
    try:
        generate.work_off(backend, left, out, work, cast, batch=4, check=stop, log=lambda m: None)
        check(False, 'must stop')
    except ttslib.Stop:
        check(True)
    again, _ = generate.pending(jobs, out, cast)
    check(0 < len(again) < len(left), len(again))
    backend = generate.DryBatch(bad)
    made, failed = generate.work_off(backend, again, out, work, cast, batch=4, log=lambda m: None)
    check(made == len(again) - 1 and failed == 1, (made, failed, len(again)))
    check(max(len(b) for b in backend.batches) == 4)
    check(sum('side character' in t for b in backend.batches for t in b) == 1 + generate.RETRIES)
    check(generate.failed_keys(out) == {'T_OTHER|p0'})
    check(generate.pending(jobs, out, cast)[0] == [], 'nothing left, the failed one is listed')
    check(len(generate.pending(jobs, out, cast, retry_failed=True)[0]) == 1)

    # out of memory halves the batch
    class OutOfMemoryError(Exception):
        pass

    class Small(generate.DryBatch):
        def batch(self, items, seed):
            if len(items) > 2:
                raise OutOfMemoryError()
            return super().batch(items, seed)
    out2 = os.path.join(tmp, 'gen', 'small')
    small = Small()
    made, failed = generate.work_off(small, generate.pending(jobs, out2, cast)[0], out2, work, cast, batch=8, log=lambda m: None)
    check(made == len(jobs) and not failed and max(len(b) for b in small.batches) <= 2)
    generate.write_manifest(out, jobs, recipes)
    return out


def test_watch(tmp):
    stop = os.path.join(tmp, 'STOP')
    gpu, ours = {'v': (12000, 3000)}, {'v': 8000}
    w = generate.Watch(stop, lambda: ours['v'], lambda: gpu['v'])
    w.settle()
    ours['v'], gpu['v'] = 9000, (12000, 2000)   # our own growth is not another program
    w.look()
    w.check()
    gpu['v'] = (12000, 500)
    room = []
    w.make_room = lambda: room.append(1)
    for _ in range(w.LOOKS - 1):
        w.look()
        w.check()   # a moment is not enough, but our own spare memory is given back
    check(len(room) == w.LOOKS - 1)
    gpu['v'] = (12000, 2000)
    w.look()
    check(not w.tight)
    gpu['v'] = (12000, 500)
    for _ in range(w.LOOKS):
        w.look()
    try:
        w.check()
        check(False, 'must yield')
    except generate.Yield:
        check(True)
    open(stop, 'w').close()
    w.look()
    try:
        w.check()
        check(False)
    except ttslib.Stop:
        check(True)
    os.remove(stop)


def test_supervise(tmp):
    stop, left, codes, waits = os.path.join(tmp, 'STOP'), [10], [], []

    def spawn(results):
        def run():
            code, progress = results.pop(0)
            left[0] -= progress
            codes.append(code)
            return code
        return run
    quiet = dict(sleep=lambda s: None, log=lambda m: None)
    check(generate.supervise(lambda: left[0], lambda: waits.append(1), spawn([(3, 4), (3, 0), (1, 2), (0, 4)]), stop, **quiet) == 0)
    check(codes == [3, 3, 1, 0] and len(waits) == 4, 'starts again by itself')
    left[0] = 10
    check(generate.supervise(lambda: left[0], lambda: None, spawn([(1, 0)] * 3), stop, **quiet) == 2, 'gives up on crashes')
    check(generate.supervise(lambda: left[0], lambda: None, spawn([(2, 0)]), stop, **quiet) == 2)


def test_locks(tmp):
    d = os.path.join(tmp, 'scratch')
    os.makedirs(d)
    reserve, game = os.path.join(d, 'pc_reserve.lock'), os.path.join(d, 'pc_game.lock')

    def put(path, text):
        with open(path, 'w') as f:
            f.write(text + '\n')
    now = [1000.0]

    def sleep(s):
        now[0] += s
    kw = dict(clock=lambda: now[0], sleep=sleep, log=lambda m: None)
    # without --turn: only under a lock of ours, which is left alone
    lock = locks.PcLock(d, **kw)
    try:
        lock.wait(lambda: None)
        check(False, 'no lock: must not start')
    except ttslib.Stop:
        check(True)
    check(not os.path.exists(reserve))
    put(reserve, 'sshd-quest voices pid 1 12:00')
    lock.wait(lambda: None)
    lock.release()
    check(lock.refusal() == '' and os.path.exists(reserve))
    put(game, 'x')
    check(lock.refusal() == 'pc_game.lock is there')
    os.remove(game)
    put(reserve, 'other program, pid 2')
    check('not ours' in lock.refusal())
    # turns: somebody else's lock is neither overwritten nor removed
    lock = locks.PcLock(d, 10, 5, **kw)
    check(not lock.take() and lock.text() == 'other program, pid 2')
    lock.release()
    check(os.path.exists(reserve))
    n = [0]

    def other_leaves():
        n[0] += 1
        if n[0] == 3:
            os.remove(reserve)
    lock.wait(other_leaves)
    check(lock.text() == lock.mine and lock.mine.startswith(locks.PREFIX + ' pid %d ' % os.getpid()) and lock.refusal() == '')
    now[0] += 601
    check(lock.refusal() == 'the turn is over')
    lock.release()
    check(not os.path.exists(reserve) and not lock.take(), 'gives it back and rests')
    start = now[0]
    lock.wait(lambda: None)
    check(now[0] - start >= 300 and lock.text() == lock.mine)
    put(reserve, 'other program, pid 3')   # somebody replaced it: theirs now
    lock.release()
    check(lock.text() == 'other program, pid 3')
    os.remove(reserve)
    put(game, 'x')
    check(not locks.PcLock(d, 10, **kw).take() and not os.path.exists(reserve), 'never while pc_game.lock is there')
    os.remove(game)
    # the worker sees it too
    lock = locks.PcLock(d, 10, **kw)
    lock.take()
    watch = generate.Watch(os.path.join(tmp, 'STOP'), lambda: 0, None, lock)
    watch.look()
    watch.check()
    put(game, 'x')
    watch.look()
    try:
        watch.check()
        check(False, 'must yield to pc_game.lock')
    except generate.Yield:
        check(True)
    os.remove(game)
    lock.release()

    # the watcher gives the lock back however it ends: done, STOP, a crashing worker, an error
    class Gate:
        need = 0

        def __init__(self, stop=False):
            self.stop = stop

        def stopped(self):
            if self.stop:
                raise ttslib.Stop('stop')

        def vram(self):
            return 10000

        def ram(self):
            return 1 << 30

    def over(command, remaining, gate=Gate()):
        lock = locks.PcLock(d, 10, 0, **kw)
        try:
            return generate.watch_over(lock, gate, lambda: '', command, remaining, os.path.join(tmp, 'STOP'), lambda m: None, sleep=sleep)
        except ttslib.Stop:
            return 'stop'
        except ZeroDivisionError:
            return 'error'
    ok = [sys.executable, '-c', 'import os,sys; t=os.environ["VOICES_LOCK_TEXT"]; '
          'sys.exit(0 if open(os.path.join(sys.argv[1],"pc_reserve.lock")).read().strip()==t else 9)', d]
    check(over(ok, lambda: 1) == 0 and not os.path.exists(reserve), 'the worker runs under our lock')
    check(over([sys.executable, '-c', 'raise SystemExit(1)'], lambda: 1) == 2 and not os.path.exists(reserve))
    check(over(ok, lambda: 1, Gate(stop=True)) == 'stop' and not os.path.exists(reserve))
    check(over(['x'], lambda: 1 / 0) == 'error' and not os.path.exists(reserve))


def test_replan(tmp):
    import argparse
    path = os.path.join(tmp, 'replan.jsonl')

    def put(speaker, stamp):
        with open(path, 'w', encoding='utf-8') as f:
            f.write(json.dumps(dict(file='100-X', label='T_1', kind='spoken', speaker=speaker, window=1, pages=['Made up words here.'], choices=[])) + '\n')
        os.utime(path, ns=(stamp, stamp))
    put('Fi', 1000)
    current = generate.planner(path, argparse.Namespace(names=None, times=None, only=None))
    out = os.path.join(tmp, 'replan')
    old = current()[0][0]
    os.makedirs(os.path.dirname(generate.clip_path(out, old)))
    open(generate.clip_path(out, old), 'wb').close()
    generate.write_manifest(out, *current())
    with open(os.path.join(out, 'manifest.tsv')) as f:
        check('fi/' in f.read())
    put('Zelda', 2000)   # the extractor changed the speaker while the generator runs
    generate.write_manifest(out, *current())
    with open(os.path.join(out, 'manifest.tsv')) as f:
        check('fi/' not in f.read(), 'the old voice clip is not taken')


C_READER = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "voices_core.h"
int main(int argc, char **argv) {
    static uint8_t d[1 << 24];
    FILE *f = fopen(argv[1], "rb");
    size_t n = fread(d, 1, sizeof d, f);
    uint32_t count;
    memcpy(&count, d + 4, 4);
    const VoiceEntry *e = (const VoiceEntry *)(d + 8);
    const VoiceEntry *r = voices_find(e, count, voices_key("T_FI", 0, 0, ""));
    VoiceValues v;
    memset(&v, 0, sizeof v);
    v.number[0] = 205;
    strcpy(v.name[1], "wooden widget");
    uint64_t out[VOICE_MAX_PARTS];
    int parts = r && r->codec == 2 ? voices_expand(d + r->offset, r->bytes, &v, out, VOICE_MAX_PARTS) : -1, found = 0;
    for (int i = 0; i < parts; i++) found += voices_find(e, count, out[i]) != 0;
    const VoiceEntry *s = voices_find(e, count, voices_key("T_STORY", 0, 0, ""));
    printf("%d %d %u %d\n", parts, found, s ? s->flags : 99, n > 8);
    return 0;
}
'''


def test_pack(tmp, out, cc):
    packed = os.path.join(tmp, 'v.svp')
    argv = [sys.executable, '-P', os.path.join(HERE, 'pack.py'), '--manifest', os.path.join(out, 'manifest.tsv'), '--out', packed]
    subprocess.run(argv, check=True, stdout=subprocess.DEVNULL, timeout=120)
    with open(packed, 'rb') as f:
        data = f.read()
    count = struct.unpack_from('<I', data, 4)[0]
    entries = {h: (at, n, samples, codec, flags) for h, at, n, samples, codec, _, flags in
               (struct.unpack_from('<QQIIHHI', data, 8 + 32 * i) for i in range(count))}
    at, n, _, codec, flags = entries[pack.fnv1a('T_FI|p0')]
    voice, steps = struct.unpack_from('<16sI', data, at)
    check(codec == 2 and voice.rstrip(b'\0') == b'fi' and steps == 5 and n == 24 + 16 * 5)
    check(entries[pack.fnv1a('T_STORY|p0')][4] == 1, 'stand-in flag')
    check(entries[pack.fnv1a('num|fi|h2')][3] == 1 and entries[pack.fnv1a('num|fi|h2')][2] > 1000)
    check(any(n.endswith('.opk') for _, _, names in os.walk(out) for n in names))
    again = os.path.join(tmp, 'w.svp')
    subprocess.run(argv[:-1] + [again], check=True, stdout=subprocess.DEVNULL, timeout=120)
    with open(again, 'rb') as f:
        check(f.read() == data, 'the cached clips give the same pack')
    if cc:
        src, exe = os.path.join(tmp, 'r.c'), os.path.join(tmp, 'r.exe')
        with open(src, 'w') as f:
            f.write(C_READER)
        subprocess.run([cc, '-std=gnu11', '-w', '-I' + os.path.join(ROOT, 'runtime', 'hle'), src, '-o', exe], check=True, timeout=120)
        got = subprocess.run([exe, packed], capture_output=True, text=True, check=True, timeout=60).stdout.split()
        # 3 fixed parts, "h2" + "5", one name
        check(got == ['6', '6', '1', '1'], got)


def test_signs():
    """a sign is read aloud by the player's character: a clip in each voice; place titles, shop menus and other signs' speakers do not count"""
    row = lambda label, kind, window, page, speaker=None: dict(label=label, kind=kind, window=window, pages=[page], choices=[], speaker=speaker, file='107-Kanban')
    rows = [row('KAN_X', 'sign', 8, 'Soup & bread! \u2014Floor Boss', 'Fi'), row('KAN_Y', 'menu', 22, "{player}"), row('TELOP_1', 'sign', 20, 'A Place'),
            row('POWUP_1', 'menu', 22, 'Shield'), row('KAN_Z', 'sign', 6, '{button} Bazaar {button}'), row('KAN_W', 'sign', 8, 'Map N: Hall')]
    jobs = {j['key']: j for j in generate.plan(rows, signs={'KAN_W|p0': 'Map. North: Hall.'})[0]}
    check(sorted(jobs) == sorted('%s|p0|%s' % (k, w) for k in ('KAN_X', 'KAN_Y', 'KAN_Z', 'KAN_W') for w in ('link', 'zelda')), sorted(jobs))
    check(jobs['KAN_X|p0|link']['text'] == 'Soup and bread! Floor Boss' and jobs['KAN_X|p0|link']['voice'] == 'link', jobs['KAN_X|p0|link'])
    check(jobs['KAN_Z|p0|zelda']['text'] == 'Bazaar' and jobs['KAN_Z|p0|zelda']['voice'] == 'zelda', jobs['KAN_Z|p0|zelda'])
    check(jobs['KAN_W|p0|zelda']['text'] == 'Map. North: Hall.', jobs['KAN_W|p0|zelda'])


def test_items():
    """what was just got is said by the narrator; names and descriptions in the Gear screen are not"""
    row = lambda label, window, page, file='003-ItemGet': dict(label=label, kind='item', window=window, pages=page, choices=[], speaker=None, file=file)
    rows = [row('ITEM_X', 5, ['You got a Tin Widget!', 'Press {button} to spin it.']), row('NAME_X', 10, ['Tin Widget']), row('CAP_X', 11, ['It spins.']),
            row('ITEM_Y', 5, ['You caught {number:0} Paper Moth! It flutters.']), row('ITEM_Z', 5, [])]
    jobs, recipes = generate.plan(rows, buttons=[dict(label='ITEM_X', page=1, scheme='touch', text='Press A to spin it.')])
    by = {j['key']: j for j in jobs}
    check(all(j['voice'] == 'narrator' and not j['standin'] for j in jobs) and by['ITEM_X|p0']['text'] == 'You got a Tin Widget!', jobs[:3])
    check(by['ITEM_X|p1|touch']['text'] == 'Press A to spin it.' and not [k for k in by if k.startswith(('NAME_X', 'CAP_X', 'ITEM_Z'))], sorted(by)[:5])
    check([r['key'] for r in recipes] == ['ITEM_Y|p0'] and recipes[0]['steps'][1] == 'n=0=0' and not recipes[0]['standin'], recipes)


def test_buttons():
    """a line that names a button: once more per kind of controls, the scheme behind its key"""
    rows = [row('T_BTN', 'Fi', ['Press the button to do the made up thing.'], '006-1KenseiNormal'), row('T_PLAIN', 'Zelda', ['A plain made up line.'], '117-Pumpkin')]
    buttons = [dict(label='T_BTN', page=0, scheme=s, text='Press the %s button.' % s) for s in ('touch', 'xbox')] + [dict(label='T_GONE', page=0, scheme='touch', text='x')]
    jobs, _ = generate.plan(rows, buttons=buttons)
    by = {j['key']: j for j in jobs}
    keys = [j['key'] for j in jobs]
    check(by['T_BTN|p0|touch']['voice'] == 'fi' and by['T_BTN|p0|touch']['text'] == 'Press the touch button.' and 'T_BTN|p0' in by)
    check('T_GONE|p0|touch' not in by and keys.index('T_BTN|p0|touch') < keys.index('T_BTN|p0|xbox') == len(keys) - 1, keys)
    jobs, _ = generate.plan(rows, buttons=buttons, first=[{'name': 'touch lines', 'schemes': ['touch']}])
    check(jobs[0]['key'] == 'T_BTN|p0|touch', [j['key'] for j in jobs])
    check('buttons named for xbox: 1 clips' in generate.report(jobs, []))


def main():
    base = os.path.join(ROOT, 'work')
    os.makedirs(base, exist_ok=True)
    cc = sys.argv[1] if len(sys.argv) > 1 else None
    with tempfile.TemporaryDirectory(dir=base) as tmp:
        jobs, recipes = test_plan()
        test_clip_checks()
        test_signs()
        test_items()
        test_buttons()
        test_files(tmp)
        test_second_takes(tmp)
        out = test_run(tmp, jobs, recipes)
        test_watch(tmp)
        test_supervise(tmp)
        test_locks(tmp)
        test_replan(tmp)
        test_pack(tmp, out, cc)
    print('test_generate: %d checks, %d failed' % tuple(checks))
    return 1 if checks[1] else 0


if __name__ == '__main__':
    sys.exit(main())
