"""Who the game data puts behind a line: placed character -> conversation flow -> message labels.

A placed NPC carries its flow entry in the roll angle of its placement: angle = file * 100 + number, entry "FFF_NN" of file FFF's MSBF
(10002 = 100_02). The entry is walked through the flow (next, branches, "start another flow" events). Read from the stage archives; names only.

  python -I sshd/tools/voices/actors.py --romfs extracted/romfs --out work/voices

writes actors.jsonl (label, file, actors): a few minutes, so extract.py reads that file and only builds it when it is missing.
Not followed: event files (zev.dat), flows started by code, and trigger actors (NpcTke and others), which say nothing about who talks.
Which actor is which character is our table below, from the game's own speaker names and the names lines give themselves."""
import argparse, collections, json, os, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', 'saves'))
import msgfiles  # noqa: E402

# actor (object name in the stage files) -> (character, or None if nameless; model archive if its name says so)
ACTORS = {
    'NpcCbFd': ('Fledge', None), 'NpcPcs': ('Fledge', None), 'NpcCbLd': ('Henya', None), 'NpcChef': (None, 'Chef'),
    'NpcSenp': ('Pipit', 'SenpaiA'), 'NpcSenb': ('Karane', 'SenpaiB'), 'NpcSkn': ('Owlan', 'ShinkanA'), 'NpcSkn2': ('Horwell', 'ShinkanB'),
    'NpcDsk': ('Gaepora', 'Daishinkan'), 'NpcKbn': ('Cawlin', 'KobunA'), 'NpcKbn2': ('Strich', 'KobunB'), 'NpcKb2N': ('Strich', 'KobunB'),
    'NpcRvl': ('Groose', 'Rival'), 'NpcRvlR': ('Groose', 'Rival'), 'NpcKnld': ('Eagus', 'Captain'), 'NpcZld': ('Zelda', 'Zelda'),
    'NpcYim': ('Impa', None), 'NpcOim': ('The Old One', 'OldInpa'), 'NpcGhm': ('Ghirahim', 'Girahim'), 'NpcTer': ('Beedle', None),
    'NpcSha': ('Sparrot', 'Uranaiya'), 'NpcPdu': ('Kina', 'PumpkinGirl'), 'NpcPma': ('Pumm', 'PumpkinMaster'),
    'NpcAkuH': ('Batreaux', None), 'NpcAkum': ('Batreaux', None), 'NpcAzFa': ('Peater', 'Azukariya'), 'NpcBgr': ('Peater', 'BambooMan'),
    'NpcAzNi': ('Peatrice', None), 'NpcSAMo': ('Mallara', 'SenpaiAMother'), 'NpcSAML': ('Mallara', 'SenpaiAMotherLOD'),
    'NpcJkMo': ('Greba', 'JunkMother'), 'NpcJkML': ('Greba', 'JunkMotherLOD'), 'NpcJkNi': ('Gondo', None),
    'NpcDoMo': ('Goselle', 'DouguyaMother'), 'NpcDoML': ('Goselle', 'DouguyaMotherLOD'), 'NpcDoNi': ('Rupin', 'Douguya_night'),
    'NpcMHNi': ('Bertie', 'MedicineHusband_night'), 'NpcMWNi': ('Luv', 'MedicineWife_night'), 'NpcDgJg': ('Dodoh', None),
    'NpcIcgK': ('Strich', None), 'NpcMlMg': ('Tubert', None), 'NpcGra': ('Gorko', 'GoronA'), 'NpcGrc': ('Gortram', 'GoronC'),
    'NpcGrd': ('Golo', 'GoronD'), 'NpcTdr': ('Lanayru', 'Thunderdragon'), 'NpcTds': ('Lanayru', None), 'NpcAdr': ('Faron', 'Waterdragon'),
    'NpcFdr': ('Eldin', 'Firedragon'), 'NpcKyuE': ('Bucha', None), 'NpcKyuW': ('Yerbal', None), 'NpcOkyu': ('Oolo', None),
    'Npckyu1': (None, None), 'Npckyu3': (None, None), 'Npckyu4': (None, None), 'NpcSlKy': (None, 'ForestMan_Sal'),
    'NpcGost': ('Phoeni', None), 'NpcDrb': (None, 'DesertRobot'), 'NpcDrbC': ('LD-301N Skipper', 'DesertRobotCap'),
    'NpcSlb2': ('LD-301S Scrapper', 'DesertRobot_Sal'), 'NpcSoBo': ('Gully', 'SoBoyA'), 'NpcSoFa': ('Jakamar', 'SoFather'),
    'NpcSoMo': ('Wryna', 'SoMother'), 'NpcSoG': ('Kukiel', 'SoGirl'), 'NpcSowo': ('Orielle', 'SoWoManA'), 'NpcSoma': ('Parrow', 'SoManA'),
    'NpcSma2': ('Keet', 'SoManB'), 'NpcSma3': (None, 'SoManC'), 'NpcSMnD': (None, 'SoManD'), 'NpcSMnE': (None, 'SoManE'),
    'NpcMoEl': ('Guld', 'MogumaOld'), 'NpcMoEN': ('Plats', None), 'NpcMoN': (None, 'Moguma'), 'NpcMoN2': (None, 'Moguma'),
    'NpcMoT': (None, None), 'NpcMoT2': (None, None), 'NpcMoS': (None, 'MogumaOld_Sal'), 'NpcMole': (None, None),
    'NpcSui': (None, None), 'NpcSuiN': (None, None), 'NpcSlRp': (None, None),
}
BY_STAGE = {('NpcChef', 'F004r'): 'Piper', ('NpcChef', 'F007r'): 'Henya'}
# talk triggers and actors that stand for several people: they say nothing about the speaker
TRIGGERS = {'NpcTke', 'NpcStr', 'NpcKen', 'NpcSalS', 'NpcInv', 'TgMien'}

# the stand-in voice of a nameless individual (speakers.py's ANON guesses from the text; here one person keeps one voice)
ANON_VOICE = {'NpcSma3': 'man_old', 'NpcSMnD': 'man_young', 'NpcSMnE': 'man2'}

GROUPS = {'Mogma*': {'Guld'}, 'Academy instructor*': {'Owlan', 'Horwell'}, 'Ancient robot*': {'LD-301N Skipper'}, 'Kikwi*': {'Bucha', 'Yerbal', 'Oolo'},
          'Parella*': set()}
# a second person speaks inside this actor's conversation: the rule (or nobody) stays. (file prefix, label)
OTHER_SPEAKER = {
    ('117-', 'BAR_29'), ('117-', 'BAR_31'), ('103-', 'Dai_01_01_2'), ('117-', 'P_A_00'), ('117-', 'P_A_01'), ('117-', 'P_A_03'),
    ('100-', 'TW_11_12'), ('100-', 'TW_11_14'), ('100-', 'TW_11_16'), ('122-', 'TOWN4_14_05'),
    ('118-', 'SALBO_09'), ('118-', 'SALBO_10'),
}
# not certain enough to apply: (file prefix, label, proposed speaker, why); written to actor_doubts.tsv
DOUBTS = [
    *[('303-', 'MT_F2_MOGUMA_%d' % n, 'Plats', 'the flow of actor NpcMoEN, whose other flows are all Plats; this one is after the story, and nothing names Plats here')
      for n in (21, 22, 23, 24)],
    ('117-', 'P_A_00', 'Keet', "in the flow of Kina's actor, but the words are about the helper, not to him"),
    ('117-', 'ELDMOG_04', 'Guld', "actor NpcMoS digs at the same spot where the elder's actor NpcMoEl gives ELDMOG_04_01"),
    *[('117-', 'NPCB_%02d' % n, 'Rusta', 'one person (actor NpcSma3, an old man with a wife); that he is Rusta is read from the text') for n in (1, 5, 11)],
    ('100-', 'TW_13_01', 'Rusta', 'the same actor NpcSma3 as the NPCB lines'),
]


def placements(romfs):
    """every placed actor of every stage: (name, stage, room, layer, params1, params2, roll angle)"""
    from set_where import lz11, u8_files
    base = os.path.join(romfs, 'Stage')
    sizes = {'OBJS': 0x24, 'OBJ ': 0x24, 'DOOR': 0x24, 'SOBS': 0x30, 'SOBJ': 0x30, 'STAS': 0x30, 'STAG': 0x30, 'SNDT': 0x30}

    def table(b, at, n):
        for i in range(n):
            e = at + 12 * i
            yield b[e:e + 4].decode('latin1'), struct.unpack_from('>H', b, e + 4)[0], e + struct.unpack_from('>I', b, e + 8)[0]

    def actors(b, secs, layer):
        for name, count, off in secs:
            size = sizes.get(name)
            for k in range(count if size else 0):
                e = off + k * size
                t = e + (32 if size == 0x30 else 20)
                yield (b[t + 8:t + 16].split(b'\0')[0].decode('latin1'), layer, *struct.unpack_from('>II', b, e), struct.unpack_from('>H', b, t + 4)[0])

    def bzs(b):
        top = list(table(b, struct.unpack_from('>I', b, 8)[0], struct.unpack_from('>H', b, 4)[0]))
        yield from actors(b, top, -1)
        for name, count, off in top:
            if name == 'LAY ':
                for layer in range(count):
                    e = off + 8 * layer
                    n, o = struct.unpack_from('>H', b, e)[0], struct.unpack_from('>I', b, e + 4)[0]
                    if n:
                        yield from actors(b, table(b, e + o, n), layer)

    for stage in sorted(os.listdir(base)):
        path = os.path.join(base, stage, 'NX', stage + '_stg_l0.arc.LZ')
        if not os.path.isfile(path):
            continue
        with open(path, 'rb') as f:
            files = u8_files(lz11(f.read()))
        rooms = [('stage', files.get('stage.bzs'))]
        rooms += [(int(n[len(stage) + 2:-4]), u8_files(d).get('room.bzs')) for n, d in files.items() if n.startswith(stage + '_r') and n.endswith('.arc')]
        for room, b in rooms:
            if b:
                for name, layer, p1, p2, roll in bzs(b):
                    yield name, stage, room, layer, p1, p2, roll


class Flows:
    def __init__(self, arcs):
        self.files, self.entries = {}, {}
        for name, (_, data) in arcs.items():
            if not name.endswith('.msbf'):
                continue
            stem = name[:-5]
            E, s = msgfiles.sections(data)
            f = s[b'FLW3']
            n, nb = struct.unpack_from(E + 'HH', f, 0)
            nodes = [struct.unpack_from(E + 'BBHIHHHH', f, 16 + 16 * i) for i in range(n)]
            branches = struct.unpack_from(E + '%dH' % nb, f, 16 + 16 * n)
            labels = [m[0] for m in msgfiles.msbt(arcs[stem + '.msbt'][1])]
            self.files[stem] = nodes, branches, labels
            fen = s.get(b'FEN1', b'\0\0\0\0')
            for g in range(struct.unpack_from(E + 'I', fen, 0)[0]):
                count, off = struct.unpack_from(E + 'II', fen, 4 + 8 * g)
                for _ in range(count):
                    ln = fen[off]
                    self.entries[fen[off + 1:off + 1 + ln].decode('ascii', 'replace')] = stem, struct.unpack_from(E + 'I', fen, off + 1 + ln)[0]
                    off += 5 + ln

    def labels(self, entry):
        """-> {(file, message label)} reachable from a flow entry"""
        if entry not in self.entries:
            return set()
        todo = [self.entries[entry]]
        seen, out = set(todo), set()
        while todo:
            stem, i = todo.pop()
            nodes, branches, labels = self.files[stem]
            kind, _, _, params, nxt, p3, p4, p5 = nodes[i]
            links = [(stem, nxt)]
            if kind == 1 and p4 < len(labels):
                out.add((stem, labels[p4]))
            elif kind == 2:
                links = [(stem, t) for t in branches[p5:p5 + p4]] if p5 != 0xFFFF else []
            elif kind == 3 and p3 == 7 and params >> 16 != 6:   # "start that flow" (6 is Fi's menu)
                links.append(self.entries.get('%03d_%02d' % (params >> 16, params & 0xFFFF), (stem, 0xFFFF)))
            for t in links:
                if t[1] < len(self.files[t[0]][0]) and t not in seen:
                    seen.add(t)
                    todo.append(t)
        return out


def build(romfs):
    """-> [{label, file, actors: [{actor, archive, character, via, places: [[stage, room, layer, entry, params1, params2]]}]}]"""
    flows = Flows(msgfiles.archives(romfs))
    found, reach = collections.defaultdict(dict), {}
    for name, stage, room, layer, p1, p2, roll in placements(romfs):
        if name not in ACTORS or name in TRIGGERS or roll in (0, 0xFFFF):
            continue
        entry = '%03d_%02d' % (roll // 100, roll % 100)
        if entry not in reach:
            reach[entry] = flows.labels(entry)
        who = BY_STAGE.get((name, stage), ACTORS[name][0])
        for key in reach[entry]:
            a = found[key].setdefault((name, who), dict(actor=name, archive=ACTORS[name][1], character=who, via='placement', places=[]))
            a['places'].append([stage, room, layer, entry, '%08x' % p1, '%08x' % p2])
    return [dict(label=label, file=stem, actors=[a for _, a in sorted(v.items(), key=lambda kv: kv[0][0])])
            for (stem, label), v in sorted(found.items(), key=lambda kv: (kv[0][0], str(kv[0][1])))]


def write(path, table):
    with open(path + '.tmp', 'w', encoding='utf-8') as f:
        for r in table:
            f.write(json.dumps(r) + '\n')
    os.replace(path + '.tmp', path)


def load(romfs, path):
    if not os.path.exists(path):
        write(path, build(romfs))
    with open(path, encoding='utf-8') as f:
        return [json.loads(line) for line in f]


def apply(rows, table, tic):
    """put what the placements say into the rows of extract.py: speaker (source 'actor'), stand-in voice, model. tic = speakers.ROBOT_TIC."""
    by = {(r['file'], r['label']): r['actors'] for r in table}
    for r in rows:
        actors = by.get((r['file'], r['label']))
        if not actors:
            continue
        r['actors'] = [a['actor'] for a in actors]
        models = sorted({a['archive'] or a['actor'] for a in actors})
        if len(models) == 1:
            r['model'] = models[0]
        who = {a['character'] for a in actors}
        if r['source'] in ('game', 'window'):
            continue
        if who == {None}:
            names = {a['actor'] for a in actors}
            if not r['speaker'] and len(names) == 1 and names <= set(ANON_VOICE):
                r['standin'] = ANON_VOICE[next(iter(names))]
            continue
        if len(who) != 1 or any(r['file'].startswith(p) and r['label'] == label for p, label in OTHER_SPEAKER):
            continue
        name, old = next(iter(who)), r['speaker']
        if old == name:
            r['confirmed'] = True
            continue
        if old and old.endswith('*') and name not in GROUPS.get(old, ()):
            continue
        if name not in ('LD-301N Skipper', 'LD-301S Scrapper') and any(map(tic.search, r['pages'])):
            continue
        if any(r['file'].startswith(p) and r['label'] == label for p, label, _, _ in DOUBTS):
            continue
        r['speaker'], r['source'] = name, 'actor'
        r.pop('standin', None)


def write_doubts(path, rows):
    with open(path + '.tmp', 'w', encoding='utf-8') as f:
        f.write('file\tlabel\tcurrent\tproposed\treason\n')
        for r in rows:
            for prefix, label, proposed, why in DOUBTS:
                if r['file'].startswith(prefix) and r['label'] == label:
                    f.write('\t'.join([r['file'], label, r['speaker'] or 'unknown (%s)' % r.get('standin', 'standin'), proposed, why]) + '\n')
    os.replace(path + '.tmp', path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--romfs', required=True)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    table = build(a.romfs)
    os.makedirs(a.out, exist_ok=True)
    write(os.path.join(a.out, 'actors.jsonl'), table)
    print('%d labels with an actor' % len(table))


if __name__ == '__main__':
    main()
