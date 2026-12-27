// Shader / pipeline prewarm driver (included by exec.c after build_pipeline). See shader_prep.h.
//
// At the first draw: the key log (cache/shader_keys.txt) is loaded, and a low-priority thread rebuilds every pipeline in
// it from the game's own Shaders.arc.gz: translate + compile the program, then build the pipeline, through the very
// functions the draw path uses (translate_program / compile_program / build_pipeline), so the game finds them ready
// when it first draws (get_program / the pipeline miss path look them up by content). A small window of builds is in
// flight at a time, so a draw that needs its own pipeline never queues behind the prewarm. Anything the log lacks is
// built by the game as before and added to the log.
//
// LARECOMP_SHADER_PREWARM=0 turns the prewarm off (the log is still written), LARECOMP_SHADER_KEYLOG=0 turns both off;
// F10 skips the rest of the prewarm (desktop). LARECOMP_SHADER_PREWARM_WINDOW=<n>: builds in flight (default 3).
extern const char *g_romfs_dir;

typedef struct { Prog *prog; Pipe *pipe; ShaderKeyRec rec; } PrepItem;

static Prog *prep_make_prog(const ShaderKeyRec *r) {
    ShaderKey vk, fk;
    memcpy(&vk, r->vk, sizeof vk);
    memcpy(&fk, r->fk, sizeof fk);
    uint64_t ck = prog_ckey(r->vs, r->fs, &vk, &fk);
    Prog *p = prep_find(prep_progs, ck);
    if (p) return p;
    uint32_t vsz = 0, fsz = 0;
    const uint8_t *vc = shader_arc_find(r->vs, &vsz), *fc = shader_arc_find(r->fs, &fsz);
    if (!vc || !fc) return NULL;
    p = calloc(1, sizeof *p);
    p->code[0] = (uint64_t)(uintptr_t)vc, p->code[1] = (uint64_t)(uintptr_t)fc;
    p->cmax[0] = vsz, p->cmax[1] = fsz;
    p->vkey = vk, p->fkey = fk;
    p->vh = r->vs, p->fh = r->fs;
    p->prepared = 1;
    if (!prep_add(prep_progs, ck, p)) { free(p); return NULL; }
    atomic_fetch_add(&prep_count, 1);
    run_translate(translate_program, p);
    return p;
}

static bool prep_poll(PrepItem *it) {  // true: this record is finished
    int ps = atomic_load(&it->prog->state);
    if (!it->pipe) {
        if (ps == 2) return true;
        if (ps != 1) return false;
        Pipe *pp = calloc(1, sizeof *pp);
        memcpy(&pp->k, it->rec.pk, sizeof pp->k);
        pp->k.prog = it->prog;
        pp->prepared = 1;
        uint64_t ph = hash_words(0xcbf29ce484222325ull, &pp->k, sizeof pp->k);
        if (!ph) ph = 1;
        if (prep_find(prep_pipes, ph) || !prep_add(prep_pipes, ph, pp)) { free(pp); return true; }
        it->pipe = pp;
        shader_prep_stat_add(SPS_PREP_PIPES, 1);
        run_job(build_pipeline, pp);
        return false;
    }
    return atomic_load(&it->pipe->state) != 0;
}

static void *prep_thread(void *arg) {
    (void)arg;
    uint64_t t0 = SDL_GetTicksNS();
    int n = shader_keys_count();
    if (!n) { LOG("[shaderprep] no key log yet (cache/shader_keys.txt): this run records one\n"); return NULL; }
    shader_prep_set(true, 0, n);
    if (!g_romfs_dir || !shader_arc_load(g_romfs_dir)) {
        LOG("[shaderprep] Shaders.arc.gz not found under %s: no prewarm (the key log is still written)\n", g_romfs_dir ? g_romfs_dir : "?");
        shader_prep_set(false, 0, n);
        return NULL;
    }
    LOG("[shaderprep] %d shader codes indexed in %.0f ms, %d pipelines to prepare\n", shader_arc_count(),
        (double)(SDL_GetTicksNS() - t0) / 1e6, n);
    int win = 3;
    { const char *e = getenv("LARECOMP_SHADER_PREWARM_WINDOW"); if (e && atoi(e) > 0 && atoi(e) <= 16) win = atoi(e); }
    PrepItem items[16];
    int nit = 0, done = 0, missing = 0, next = 0;
    while (next < n || nit) {
#ifndef __ANDROID__
        { int nk = 0; const bool *ks = SDL_GetKeyboardState(&nk); if (ks && nk > SDL_SCANCODE_F10 && ks[SDL_SCANCODE_F10]) shader_prep_skip(); }
#endif
        bool skip = shader_prep_skipped();
        bool progress = false;
        for (int i = 0; i < nit;) {
            if (prep_poll(&items[i])) { items[i] = items[--nit]; done++; progress = true; shader_prep_set(true, done, n); }
            else i++;
        }
        while (!skip && next < n && nit < win) {
            ShaderKeyRec cur;
            if (!shader_keys_get(next++, &cur)) { done++; continue; }
            Prog *p = prep_make_prog(&cur);
            if (!p) { missing++; done++; shader_prep_set(true, done, n); continue; }
            items[nit++] = (PrepItem){p, NULL, cur};
            progress = true;
        }
        if (skip && next < n) next = n;  // (what is in flight finishes)
        if (!progress) SDL_Delay(2);
    }
    LOG("[shaderprep] %s: %d of %d pipelines prepared in %.1f s (%d not in the game archive)\n",
        shader_prep_skipped() ? "skipped" : "done", done - missing, n, (double)(SDL_GetTicksNS() - t0) / 1e9, missing);
    shader_prep_set(false, done, n);
    return NULL;
}

static void shader_prep_start(void) {
    static bool started;
    if (started) return;
    started = true;
    const char *e = getenv("LARECOMP_SHADER_KEYLOG");
    if (e && *e == '0') return;
    shader_keys_init(sizeof(ShaderKey), sizeof(PipeKey));
    e = getenv("LARECOMP_SHADER_PREWARM");
    if (e && *e == '0') return;
    pthread_t t;
    if (pthread_create(&t, NULL, prep_thread, NULL) == 0) pthread_detach(t);
}
