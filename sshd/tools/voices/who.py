"""The page to check who says what: a card per speaker with picture, voice and lines, the unsure ones first (served by listen.py).

A unit is a character, or for lines whose speaker is only guessed or a group: the lines of one actor (or one label prefix) in one text file.
Answers go to work/voices/checks.jsonl: {id, answer: "right" | "other", who, note, labels, time}. Pictures: work/voices/portraits (portraits.py), who stands
behind a line: work/voices/actors.jsonl. All of it is game data: it stays in work/."""
import collections, hashlib, html, json, os, re, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import characters, generate, voicekeys  # noqa: E402

PLACES = (('1', 'Skyloft'), ('2', 'Faron'), ('3', 'Eldin'), ('4', 'Lanayru'), ('5', 'the sky and story scenes'))
CSS = '''.g{display:grid;grid-template-columns:repeat(auto-fill,minmax(min(100%,440px),1fr));gap:16px;margin-top:12px}.w{border:1px solid #8886;border-radius:12px;padding:12px;display:grid;
grid-template-columns:132px 1fr;gap:4px 14px;align-content:start}.w>*{min-width:0}.w .pic{grid-row:1/span 2;width:132px;height:165px;border-radius:8px;object-fit:cover;object-position:top;background:#8882;display:grid;place-items:center;
text-align:center;font-size:14px}.w h3{font-size:20px;margin:0;overflow-wrap:anywhere}.w .i{font-size:15px;margin:2px 0;opacity:.8}.w .l{grid-column:1/-1}.w .l p{margin:10px 0 3px;font-size:15px}.w audio{height:40px}
.w .b{grid-column:1/-1;display:flex;flex-wrap:wrap;gap:8px;margin-top:12px}.w .y{background:#1f6f43;color:#fff;border-color:#1f6f43}.w.done{opacity:.55}.w form{grid-column:1/-1;display:grid;gap:8px;margin-top:8px}
.w select,.w input{font:inherit;min-height:44px;border-radius:9px;border:1px solid #8888;padding:6px 10px;width:100%;box-sizing:border-box}.w details{grid-column:1/-1;margin-top:8px}.w summary{min-height:32px;cursor:pointer}
h2.s{margin:30px 0 2px}#q{font:inherit;min-height:44px;width:100%;box-sizing:border-box;border-radius:9px;border:1px solid #8888;padding:6px 12px;margin-top:10px}[hidden]{display:none!important}'''
JS = '''async function who(c,b){let ok=false;try{ok=(await fetch('/who',{method:'POST',headers:{'Content-Type':'application/json','X-Voices':'1'},body:JSON.stringify(b)})).ok}catch(_){}
c.querySelector('.st').textContent=ok?(b.answer==='right'?'Marked as right.':'Noted: '+(b.who||'someone else')+'.'):'That was not saved. Please try again.';if(ok){c.classList.add('done');c.querySelector('form').hidden=true}}
document.addEventListener('click',e=>{const c=e.target.closest('.w');if(!c)return;if(e.target.matches('.y'))who(c,{id:c.id,answer:'right',who:'',note:''});if(e.target.matches('.o')){const f=c.querySelector('form');f.hidden=!f.hidden}});
document.addEventListener('submit',e=>{const c=e.target.closest('.w');if(!c)return;e.preventDefault();const d=new FormData(e.target);who(c,{id:c.id,answer:'other',who:d.get('who'),note:d.get('note')})});
document.addEventListener('toggle',async e=>{const d=e.target;if(!d.matches||!d.matches('details[data-l]')||!d.open||d.dataset.f)return;d.dataset.f=1;const t=d.querySelector('div');try{t.innerHTML=await(await fetch('/l/'+d.dataset.l)).text()}catch(_){t.textContent='Could not load the lines.';delete d.dataset.f}},true);
const q=document.getElementById('q');if(q)q.oninput=()=>document.querySelectorAll('.w').forEach(c=>c.hidden=!c.dataset.n.includes(q.value.trim().toLowerCase()));'''


def nice(name):
    return name.rstrip('*').replace('_', ' ')


def place(file):
    return next((p for d, p in PLACES if file[:1] == d), '')


class Who:
    def __init__(self, work):
        self.work, self.stamp, self.units, self.order = work, None, {}, []

    def path(self, *p):
        return os.path.join(self.work, *p)

    def refresh(self):
        """read again only what changed"""
        stamp = tuple(os.path.getmtime(p) if os.path.exists(p) else 0 for p in (self.path('dialogue.jsonl'), self.path('actors.jsonl'), self.path('portraits', 'index.json')))
        if stamp == self.stamp:
            return
        with open(self.path('dialogue.jsonl'), encoding='utf-8') as f:
            rows = [json.loads(line) for line in f]
        actors, pics = {}, []
        if os.path.exists(self.path('actors.jsonl')):
            with open(self.path('actors.jsonl'), encoding='utf-8') as f:
                actors = {(r['file'], r['label']): r['actors'] for r in map(json.loads, f)}
        if os.path.exists(self.path('portraits', 'index.json')):
            with open(self.path('portraits', 'index.json'), encoding='utf-8') as f:
                pics = json.load(f)
        jobs = {j['key']: j for j in generate.plan(rows)[0]}
        self.amb = amb = voicekeys.table(rows)
        by_name = {}
        for p in pics:
            for n in re.split(r'[,/;]\s*', p.get('character') or ''):
                if n.strip():   # (a picture without a name is nobody's by name)
                    by_name.setdefault(n.strip().lower(), p['file'])
        by_model = {(p.get('archive') or '').lower(): p['file'] for p in reversed(pics)}
        units = collections.OrderedDict()
        for r in rows:
            if r['kind'] != 'spoken' or not r['pages']:
                continue
            name, who = r['speaker'], actors.get((r['file'], r['label']), [])
            sure = bool(name) and not name.endswith('*')
            if sure:
                key = name
            else:
                model = (who[0].get('archive') or who[0].get('actor') or '') if len(who) == 1 else ''
                # (a kind that shares one voice, as the Mogmas: one card for each part of the world, not one for each message)
                key = '%s|%s' % (name, r['file']) if name else '?|%s|%s' % (r['file'], model or re.sub(r'(_?\d+[a-z]?)+$', '', r['label'].split(':')[0]))
            u = units.setdefault(key, dict(name=name or '', sure=sure, rows=[], models=collections.Counter(), files=collections.Counter(), voices=collections.Counter(), sources=collections.Counter()))
            u['rows'].append(r)
            u['files'][r['file']] += len(r['pages'])
            u['sources'][r['source']] += len(r['pages'])
            for a in who:
                u['models'][(a.get('archive') or '').lower()] += 1
            for i in range(len(r['pages'])):
                j = jobs.get('%s|p%d' % (voicekeys.name(r['label'], r['file'], amb), i))
                if j:
                    u['voices'][j['voice']] += 1
        self.units, self.jobs = {}, jobs
        for key, u in units.items():
            u['id'] = 'u' + hashlib.md5(key.encode()).hexdigest()[:10]
            u['pages'] = sum(len(r['pages']) for r in u['rows'])
            u['voice'] = u['voices'].most_common(1)[0][0] if u['voices'] else ''
            u['pic'] = by_name.get(nice(u['name']).lower()) or next((by_model[m] for m, _ in u['models'].most_common() if m and m in by_model), None)
            u['model'] = next((m for m, _ in u['models'].most_common() if m), '')
            self.units[u['id']] = u
        self.order = sorted(self.units.values(), key=lambda u: (u['sure'], -u['pages']))
        self.stamp = stamp

    def sample(self, voice):
        """the picked take, for cards none of whose lines is recorded yet"""
        try:
            with open(self.path('cast.json'), encoding='utf-8') as f:
                c = json.load(f)[voice]
        except (FileNotFoundError, KeyError):
            return ''
        return '<p>A sample of this voice</p><audio controls preload="none" src="/a/%s.mp3"></audio>' % os.path.basename(c['ref_wav'])[:-4]

    def checks(self):
        out = {}
        try:
            with open(self.path('checks.jsonl'), encoding='utf-8') as f:
                for line in f:
                    r = json.loads(line)
                    out[r['id']] = r
        except FileNotFoundError:
            pass
        return out

    def check(self, r):
        self.refresh()
        u = self.units.get(r.get('id'))
        if not u or r.get('answer') not in ('right', 'other') or not all(isinstance(r.get(k), str) and len(r[k]) < 200 for k in ('who', 'note')):
            return False
        with open(self.path('checks.jsonl'), 'a', encoding='utf-8') as f:
            f.write(json.dumps({'id': u['id'], 'name': u['name'], 'voice': u['voice'], 'answer': r['answer'], 'who': r['who'], 'note': r['note'],
                                'labels': [x['label'] for x in u['rows']], 'time': time.time()}) + '\n')
        return True

    def lines(self, u, most, long_first=False):
        """-> html of lines, those with a finished recording first when only a few are shown"""
        out = []
        for r in u['rows']:
            for i, text in enumerate(r['pages']):
                j = self.jobs.get('%s|p%d' % (voicekeys.name(r['label'], r['file'], self.amb), i))
                p = generate.clip_path(self.path('gen', 'breeze'), j) if j else ''
                out.append((bool(p) and os.path.exists(p), text, p))
        if long_first:
            good = sorted(out, key=lambda x: (not x[0], abs(len(x[1]) - 90)))
            out = good[:most]
        rest = len(out) - most
        body = ''.join('<p>%s</p>%s' % (html.escape(re.sub(r'\{(\w+)\}', r'(\1)', t)), '<audio controls preload="none" src="/c/%s.mp3"></audio>' % '/'.join(p.replace(os.sep, '/')[:-4].split('/')[-2:]) if ok else '')
                       for ok, t, p in out[:most])
        return body + ('<p>and %d more</p>' % rest if rest > 0 else '')

    def card(self, u, done):
        e = html.escape
        name = nice(u['name']) or 'Unknown speaker'
        where = ' and '.join(filter(None, dict.fromkeys(place(f) for f, _ in u['files'].most_common(3))))
        voice = characters.VOICES.get(u['voice'], ([], ''))[0]
        voice = nice(voice[0]) if voice else u['voice'].replace('_', ' ')
        info = ['%d line%s, %s' % (u['pages'], '' if u['pages'] == 1 else 's', 'heard in ' + where if where else 'heard in many places')]
        if not u['sure']:
            info.append('Voice now: %s' % voice)
            if u['name']:
                name, twins = 'Unnamed ' + name, [x for x in self.order if x['name'] == u['name'] and not x['sure']]
                info.append('Several of them share these lines and this one voice')
                if len(twins) > 1:
                    info.append('Group %d of %d: the game keeps their lines in %d lists, one for each part of its world' % (twins.index(u) + 1, len(twins), len(twins)))
            else:
                info.append('The game files do not name this one')
        elif not u['name']:
            info.append('Voice: %s' % voice)
        pic = '<img class="pic" loading="lazy" alt="Picture of %s" src="/p/%s">' % (e(name), e(u['pic'])) if u['pic'] else '<div class="pic">No picture yet</div>'
        opts = ''.join('<option>%s</option>' % e(n) for n in sorted({nice(n) for v in characters.VOICES.values() for n in v[0]}))
        lines = self.lines(u, 2 if u['sure'] else 3, True)
        if '<audio' not in lines:
            lines += self.sample(u['voice'])
        return ('<div class="w%s" id="%s" data-n="%s">%s<h3>%s</h3><div>%s</div><div class="l">%s</div><details data-l="%s"><summary>All lines</summary><div>Loading</div></details>'
                '<div class="b"><button class="y">That is right</button><button class="o">It is someone else</button><span class="st" role="status">%s</span></div>'
                '<form hidden><label>Who is it?<select name="who"><option value="">Pick a name</option><option>Someone not in this list</option>%s</select></label>'
                '<label>Anything to add<input name="note" maxlength="180"></label><button>Save</button></form></div>') % (
            ' done' if done else '', u['id'], e((name + ' ' + where + ' ' + u['model']).lower()), pic, e(name), ''.join('<p class="i">%s</p>' % e(x) for x in info),
            lines, u['id'], ('Marked as right.' if done['answer'] == 'right' else 'Noted: %s.' % e(done['who'] or 'someone else')) if done else '', opts)

    def page(self):
        self.refresh()
        done, parts = self.checks(), []
        for title, sub, sure in (('Not sure who this is', 'Look and listen: is this someone you know?', False), ('Everyone else', 'These have a name. Tell me if a picture, a voice or a line does not fit.', True)):
            us = [u for u in self.order if u['sure'] == sure]
            if us:
                parts.append('<h2 class="s">%s (%d)</h2><p>%s</p><div class="g">%s</div>' % (title, len(us), sub, ''.join(self.card(u, done.get(u['id'])) for u in us)))
        return '<input id="q" type="search" placeholder="Find a name or a place" aria-label="Find a name or a place">' + ''.join(parts)

    def all_lines(self, uid):
        self.refresh()
        return self.lines(self.units[uid], 80) if uid in self.units else None
