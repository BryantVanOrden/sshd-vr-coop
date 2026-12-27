"""The name a label's clips are keyed by. Labels repeat across message files with different text, so those get "<label>@<file number>".

  python -P sshd/tools/voices/voicekeys.py --rows work/voices/dialogue.jsonl    writes runtime/hle/voices_labels.h (labels and numbers only)

The game shows the text of its current message file if that has the label, else of the first file (in its own order) that has it
(dMessage, *(main+0x192e040), index at +0x5e8; the search: main+0xdb7bac). runtime/hle/voices_core.h voices_name_of does the same.
A label whose text is the same everywhere keeps its plain name, so clips already made stay valid.
"""
import argparse, collections, json, os

# the game's text files in its own order (the name table at main+0x166c3f8); the index is what it holds as the current file
FILES = ['000-Test', '001-Action', '002-System', '003-ItemGet', '004-Object', '005-Tutorial', '006-KenseiNormal'] + \
    ['006-%dKenseiNormal' % n for n in range(1, 10)] + '''007-MapText 008-Hint word 100-Town 101-Shop 102-Zelda 103-DaiShinkan 104-Rival
105-Terry 106-DrugStore 107-Kanban 108-ShinkanA 109-TakeGoron 110-DivingGame 111-FortuneTeller 112-Trustee 113-RemodelStore 114-Friend 115-Town2
116-InsectGame 117-Pumpkin 118-Town3 119-Captain 120-Nushi 121-AkumaKun 122-Town4 123-Town5 124-Town6 125-D3 150-Siren 198-Test 199-Demo
200-Forest 201-ForestD1 202-ForestD2 203-ForestF2 204-ForestF3 250-ForestSiren 251-Salvage 299-Demo 300-Mountain 301-MountainD1 302-Anahori
303-MountainF2 304-MountainD2 305-MountainF3 350-MountainSiren 351-Salvage 399-Demo 400-Desert 401-DesertD2 402-DesertF2 403-DesertD1
404-DesertF3 405-DesertD2Clear 406-TrolleyRace 450-DesertSiren 451-Salvage 460-RairyuMinigame 499-Demo 500-CenterField 501-Inpa
502-CenterFieldBack 503-Goron 510-Salvage 599-Demo 009-SpeakerName 010-ControllPanel'''.split()

HEADER = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'runtime', 'hle', 'voices_labels.h')


def number(file):
    return int(file.split('-')[0])


def table(rows):
    """-> {label: {file: the file its clips are named after}} for the labels whose text differs between files and is spoken somewhere"""
    by = collections.defaultdict(dict)
    for r in rows:
        if r.get('label') and r.get('file') in FILES and r.get('kind') != 'test':   # (the game never loads the test texts in play)
            by[r['label']][r['file']] = r
    out = {}
    for label, files in by.items():
        order = sorted(files, key=FILES.index)
        said = {f: (tuple(files[f]['pages']), tuple(files[f]['choices'])) for f in order}
        if len(set(said.values())) < 2 or not any(r['kind'] == 'spoken' for r in files.values()):
            continue
        out[label] = {f: next(g for g in order if said[g] == said[f]) for f in order}
        numbers = [number(f) for f in set(out[label].values())]
        assert len(set(numbers)) == len(numbers), 'two files of %s share a number' % label
    return out


def name(label, file, amb):
    """the name in the keys for this label as `file` has it"""
    return '%s@%d' % (label, number(amb[label][file])) if file in amb.get(label, ()) else label


def header(amb):
    lines = ['// Written by sshd/tools/voices/voicekeys.py from the game\'s message files (labels and numbers only): the labels whose text differs between',
             '// files. `file` is the game\'s index of a text file that has the label, `as` the number in the key "<label>@<as>". Sorted by label, then file.',
             '#pragma once', '#include <stdint.h>',
             'typedef struct { const char *label; uint8_t file; uint16_t as; } VoiceAmbiguous;',
             'static const VoiceAmbiguous k_voice_ambiguous[] = {']
    for label in sorted(amb):
        for f, g in amb[label].items():
            lines.append('    {"%s", %d, %d},' % (label, FILES.index(f), number(g)))
    return '\n'.join(lines + ['};', ''])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--rows', default='work/voices/dialogue.jsonl')
    ap.add_argument('--out', default=HEADER)
    a = ap.parse_args()
    with open(a.rows, encoding='utf-8') as f:
        amb = table([json.loads(line) for line in f])
    with open(a.out, 'w', encoding='utf-8', newline='\n') as f:
        f.write(header(amb))
    print('%d labels whose text differs between files' % len(amb))


if __name__ == '__main__':
    main()
