"""The page where the voices are picked: every auditioned character without a pick, three takes each, with buttons.

  python -P sshd/tools/voices/listen.py [--work work/voices] [--port 8471]      (127.0.0.1 only)

A pick goes to work/voices/cast.json (as audition.py --pick) and picks.jsonl; "make three new ones" only to picks.jsonl. Clips are game audio: nothing
here leaves the ignored work folder. New characters show up by themselves while audition.py runs."""
import argparse, html, http.server, json, os, re, subprocess, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import audition, characters, ttslib, who  # noqa: E402

LOCK = threading.Lock()
CSS = ''':root{color-scheme:light dark}body{font:17px/1.45 system-ui,sans-serif;max-width:1000px;margin:0 auto;padding:20px}h1{font-size:26px;margin:0 0 4px}
article{border-top:1px solid #8886;margin-top:26px;padding-top:14px}h2{margin:0}.d{margin:2px 0 10px;opacity:.75;font-size:15px}
.r{display:grid;grid-template-columns:repeat(auto-fit,minmax(270px,1fr));gap:14px}section{border:1px solid #8886;border-radius:10px;padding:10px 14px}h3{margin:2px 0}
section p{margin:10px 0 4px;font-size:15px}audio{width:100%}button{font:inherit;min-height:44px;padding:8px 16px;border-radius:9px;border:1px solid #8888;cursor:pointer}
.p{width:100%;margin-top:12px;background:#1f6f43;color:#fff;border-color:#1f6f43}.n{margin-top:12px}#m{margin:0}'''
JS = '''const m=document.getElementById('m');document.addEventListener('play',e=>{document.querySelectorAll('audio').forEach(a=>{if(a!==e.target)a.pause()})},true);
document.addEventListener('click',async e=>{const b=e.target.closest('button[data-v]');if(!b)return;const c=b.closest('article');c.querySelectorAll('button').forEach(x=>x.disabled=true);
let ok=false;try{const r=await fetch('/pick',{method:'POST',headers:{'Content-Type':'application/json','X-Voices':'1'},body:JSON.stringify({voice:b.dataset.v,take:+b.dataset.t})});ok=r.ok}catch(_){}
if(ok){c.querySelectorAll('audio').forEach(a=>a.pause());m.textContent=b.dataset.t>0?c.dataset.n+' '+b.dataset.t+' saved.':'Three new ones for '+c.dataset.n+' are noted.';c.remove()}
else{m.textContent='That was not saved. Please try again.';c.querySelectorAll('button').forEach(x=>x.disabled=false)}});
const s0=document.body.dataset.s;setInterval(async()=>{if([...document.querySelectorAll('audio')].some(a=>!a.paused))return;try{const s=await(await fetch('/state')).text();
if(s!==document.body.dataset.s){if(scrollY<200)location.reload();else m.textContent='',document.getElementById('new').hidden=false}}catch(_){}},15000);'''


def title(vid):
    names = characters.VOICES[vid][0] if vid in characters.VOICES else []
    return names[0].rstrip('*') if names else vid.replace('_', ' ').title()


class Store:
    def __init__(self, work):
        self.work, self.dir, self.who = work, os.path.join(work, 'audition'), who.Who(work)

    def load(self, name, default):
        try:
            with open(os.path.join(self.work, name), encoding='utf-8') as f:
                return json.load(f)
        except FileNotFoundError:
            return default

    def again(self):
        """voice -> time of the last "make new ones"; its clips older than that are not shown"""
        out = {}
        try:
            with open(os.path.join(self.work, 'picks.jsonl'), encoding='utf-8') as f:
                for line in f:
                    r = json.loads(line)
                    if r['take'] == 0:
                        out[r['voice']] = r['time']
        except FileNotFoundError:
            pass
        return out

    def waiting(self):
        """-> {voice: {take: [(file, text)]}}: complete sets of characters without a pick"""
        clips, cast, again, out = self.load('audition/index.json', {'clips': {}})['clips'], self.load('cast.json', {}), self.again(), {}
        for name, c in clips.items():
            vid, path = c['character'], os.path.join(self.dir, name)
            if vid not in cast and os.path.exists(path) and os.path.getmtime(path) > again.get(vid, 0):
                out.setdefault(vid, {}).setdefault(c['take'], []).append((name, c['text']))
        return {v: t for v, t in out.items() if len(t) == audition.TAKES and all(len(x) == 2 for x in t.values())}

    def pick(self, vid, take):
        with LOCK:
            if vid not in self.waiting() or take not in (0, 1, 2, 3):
                return False
            if take:
                audition.pick(self.work, vid, take)
            with open(os.path.join(self.work, 'picks.jsonl'), 'a', encoding='utf-8') as f:
                f.write(json.dumps({'voice': vid, 'take': take, 'time': time.time()}) + '\n')
            return True

    def mp3(self, name, folder=None):
        folder = folder or self.dir
        src, out = os.path.join(folder, name), os.path.join(folder, 'mp3', name[:-4] + '.mp3')
        with LOCK:
            if not os.path.exists(out) or os.path.getmtime(out) < os.path.getmtime(src):
                os.makedirs(os.path.dirname(out), exist_ok=True)
                subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', src, '-b:a', '96k', out], check=True, timeout=60)
        with open(out, 'rb') as f:
            return f.read()

    def state(self):
        return ','.join('%s:%d' % (v, max(os.path.getmtime(os.path.join(self.dir, n)) for x in t.values() for n, _ in x)) for v, t in sorted(self.waiting().items()))


def page(store):
    parts = []
    for vid, takes in store.waiting().items():
        e, n = html.escape, html.escape(title(vid))
        cards = ''
        for t in sorted(takes):
            stamp = int(os.path.getmtime(os.path.join(store.dir, takes[t][0][0])))
            cards += '<section><h3>%s %d</h3>%s<button class="p" data-v="%s" data-t="%d">Pick %s %d</button></section>' % (
                n, t, ''.join('<p>%s</p><audio controls preload="metadata" src="/a/%s.mp3?%d"></audio>' % (e(text), e(f[:-4]), stamp) for f, text in sorted(takes[t])), e(vid), t, n, t)
        parts.append('<article data-n="%s"><h2>%s</h2><p class="d">%s</p><div class="r">%s</div><button class="n" data-v="%s" data-t="0">Make three new ones</button></article>'
                     % (n, n, e(characters.VOICES.get(vid, ([], ''))[1]), cards, e(vid)))
    head = '<h1>Pick the voices</h1><p>%d waiting for you.</p>' % len(parts) if parts else ''
    return ('<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Who says what</title><style>%s</style>'
            '<body data-s="%s">%s<p id="m" role="status"></p><p id="new" hidden><button onclick="location.reload()">Show new characters</button></p>%s<h1>Who says what</h1>%s<script>%s</script></html>'
            % (CSS + who.CSS, html.escape(store.state()), head, ''.join(parts), store.who.page(), JS + who.JS)).encode()


class Handler(http.server.BaseHTTPRequestHandler):
    store = None

    def send(self, code, body, kind='text/plain; charset=utf-8', extra=()):
        self.send_response(code)
        for k, v in (('Content-Type', kind), ('Content-Length', str(len(body))), ('Cache-Control', 'no-store'), *extra):
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = self.path.split('?')[0]
        m = re.fullmatch(r'/a/([a-z0-9_]+)\.mp3', path)
        if path == '/':
            return self.send(200, page(self.store), 'text/html; charset=utf-8')
        if path == '/state':
            return self.send(200, self.store.state().encode())
        c = re.fullmatch(r'/c/([a-z0-9_]+)/([A-Za-z0-9_]+)\.mp3', path)      # a finished line
        p = re.fullmatch(r'/p/([A-Za-z0-9_.-]+\.png)', path)                 # a picture
        u = re.fullmatch(r'/l/(u[0-9a-f]{10})', path)                         # all lines of a card
        folder = os.path.join(self.store.work, 'gen', 'breeze', c[1]) if c else self.store.dir
        if u:
            body = self.store.who.all_lines(u[1])
            return self.send(200, body.encode(), 'text/html; charset=utf-8') if body is not None else self.send(404, b'not found')
        if p and os.path.exists(os.path.join(self.store.work, 'portraits', p[1])):
            with open(os.path.join(self.store.work, 'portraits', p[1]), 'rb') as f:
                return self.send(200, f.read(), 'image/png')
        m = c or m
        name = m[m.lastindex] + '.wav' if m else ''
        if not m or not os.path.exists(os.path.join(folder, name)):
            return self.send(404, b'not found')
        data = self.store.mp3(name, folder)
        r = re.fullmatch(r'bytes=(\d+)-(\d*)', self.headers.get('Range') or '')   # (phones ask for parts)
        if r and int(r[1]) < len(data):
            a, b = int(r[1]), min(int(r[2]) if r[2] else len(data) - 1, len(data) - 1)
            return self.send(206, data[a:b + 1], 'audio/mpeg', (('Accept-Ranges', 'bytes'), ('Content-Range', 'bytes %d-%d/%d' % (a, b, len(data)))))
        self.send(200, data, 'audio/mpeg', (('Accept-Ranges', 'bytes'),))

    def do_POST(self):
        n = int(self.headers.get('Content-Length') or 0)
        if self.path not in ('/pick', '/who') or n > 900 or self.headers.get('X-Voices') != '1':   # (the header keeps other sites' forms out)
            return self.send(403, b'no')
        try:
            r = json.loads(self.rfile.read(n))
            ok = self.store.who.check(r) if self.path == '/who' else isinstance(r['voice'], str) and isinstance(r['take'], int) and self.store.pick(r['voice'], r['take'])
        except (ValueError, KeyError, TypeError, AttributeError):
            ok = False
        self.send(200 if ok else 400, b'ok' if ok else b'no')

    def log_message(self, *a):
        pass


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--work', default='work/voices')
    ap.add_argument('--port', type=int, default=8471)
    a = ap.parse_args()
    Handler.store = Store(ttslib.work_dir(a.work))
    http.server.ThreadingHTTPServer(('127.0.0.1', a.port), Handler).serve_forever()
