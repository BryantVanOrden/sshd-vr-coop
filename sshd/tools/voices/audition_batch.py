"""audition.py's takes, eight at a time (about eight times as fast), and new takes for characters sent back on the picking page.

In WSL / Linux:  ~/breeze/venv/bin/python -P sshd/tools/voices/audition_batch.py --model-dir ~/breeze/model [--voices a,b]
Per character: three takes of line 1 designed from the description, then line 2 directed in each take's own voice. Same files and index.json."""
import argparse, json, os, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import audition, characters, generate, listen, ttslib  # noqa: E402

RETRIES = 3


def jobs_for(store, rows, voices, log=print):
    """-> [(voice, take, line, name, lines)] still to make, the biggest parts first; nothing for characters that are picked"""
    cast, again, clips, out = store.load('cast.json', {}), store.again(), store.load('audition/index.json', {'clips': {}})['clips'], []
    for vid in sorted((v for v in voices if v not in cast), key=lambda v: -audition.pages_of(rows, v)):
        try:
            lines = audition.typical_lines(rows, vid)
        except ttslib.Stop as e:
            log('skipped: %s' % e)
            continue
        for take in range(1, audition.TAKES + 1):
            for n in (1, 2):
                name = '%s_%d_%d.wav' % (vid, take, n)
                path = os.path.join(store.dir, name)
                if name not in clips or not os.path.exists(path) or os.path.getmtime(path) < again.get(vid, 0):
                    out.append((vid, take, n, name, lines))
    return out


def run(backend, store, jobs, check, batch=8, log=print, clock=time.time):
    index = store.load('audition/index.json', {'clips': {}})
    path = os.path.join(store.dir, 'index.json')
    made, tries = 0, {}
    # characters in groups that fill whole batches: line 1 of a group, then line 2 with those clips as the reference
    voices = list(dict.fromkeys(j[0] for j in jobs))
    for i in range(0, len(voices), batch):
        group = [j for j in jobs if j[0] in voices[i:i + batch]]
        for n in (1, 2):
            todo = [j for j in group if j[2] == n]
            while todo:
                check()
                part, todo = todo[:batch], todo[batch:]
                items = []
                for vid, take, _, _, lines in part:
                    if n == 1:
                        items.append(dict(text=lines[0], instruction=characters.VOICES[vid][1]))
                    else:
                        items.append(dict(text=lines[1], instruction=ttslib.direction_for(lines[1]), ref_text=lines[0],
                                          ref_wav=os.path.join(store.dir, '%s_%d_1.wav' % (vid, take))))
                seed = int(clock() * 10) % (1 << 30)
                started = time.time()
                for j, item, (x, rate) in zip(part, items, backend.batch(items, seed)):
                    x = ttslib.trim(x, rate)
                    why = generate.check_clip(x, rate, item['text'])
                    tries[j[3]] = tries.get(j[3], 0) + 1
                    if why and tries[j[3]] <= RETRIES:
                        todo.append(j)
                        continue
                    ttslib.write_wav(os.path.join(store.dir, j[3]), x, rate)
                    index['clips'][j[3]] = dict(character=j[0], take=j[1], line=n, backend='breeze', seed=seed, description=characters.VOICES[j[0]][1],
                                                instruction=item['instruction'], text=item['text'], seconds_audio=round(len(x) / rate, 2), problem=why)
                    made += 1
                with open(path + '.part', 'w', encoding='utf-8') as f:
                    json.dump(index, f, indent=1)
                os.replace(path + '.part', path)
                log('%d/%d clips, the last %d in %.0f s' % (made, len(jobs), len(part), time.time() - started))
    return made


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--model-dir', required=True)
    ap.add_argument('--repo', default=os.path.expanduser('~/breeze/code/breeze-tts-main'))
    ap.add_argument('--work', default='work/voices')
    ap.add_argument('--voices', default=','.join(characters.AUDITION))
    ap.add_argument('--batch', type=int, default=8)
    a = ap.parse_args()
    import backend_breeze_batch
    work = ttslib.work_dir(a.work)
    store, stop = listen.Store(work), os.path.join(work, 'STOP')

    def log(msg):
        print(time.strftime('%H:%M:%S'), msg, flush=True)
    with open(os.path.join(work, 'dialogue.jsonl'), encoding='utf-8') as f:
        rows = [json.loads(line) for line in f]
    jobs = jobs_for(store, rows, a.voices.split(','), log)
    log('%d clips to make' % len(jobs))
    if not jobs:
        return 0
    ttslib.low_priority()
    os.environ['HF_HUB_OFFLINE'] = os.environ['TRANSFORMERS_OFFLINE'] = '1'
    backend = backend_breeze_batch.BreezeBatch(os.path.expanduser(a.model_dir), a.repo, a.batch)
    try:
        gate = ttslib.Gate(backend.need_mib, stop, log=log)
        gate.before_load(backend.missing)
        backend.load()
        run(backend, store, jobs, gate.check, a.batch, log)
    except ttslib.Stop as e:
        log(e)
        return 2
    log('ALL SAMPLES DONE')
    return 0


if __name__ == '__main__':
    sys.exit(main())
