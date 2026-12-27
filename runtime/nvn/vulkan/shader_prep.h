// Shader / pipeline prewarm support (shaderprep): the key log, the index of the game's shader code, the frame
// statistics. The prewarm driver itself lives in exec_prep.inc (it needs exec.c's program and pipeline tables).
//
// Idea and the archive layout follow SkywardRecomp's runtime/nvn/shader_prep.c and its commit b27e251 (MIT,
// github.com/Ramasanjaya22/SkywardRecomp), and the sister Breath of the Wild project's shader_warm / shader_keylog.
// Nothing extracted from the game is stored: the key log holds one-way hashes of shader code plus pipeline state, in
// the user's own cache folder; the shader code is read from the player's own Shaders.arc.gz at run time.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Cache folder (default "cache", relative to the data root; LARECOMP_SHADER_CACHE_DIR=<dir> picks another one, e.g. an
// empty one for a cold test). `name` is appended ("spirv/x.spv"); the folder is created on demand.
const char *shader_cache_dir(void);
void shader_cache_path(char *out, size_t n, const char *name);

// 64-bit FNV-1a of a stage's code bytes (what identifies a shader in the key log)
uint64_t shader_code_hash(const uint8_t *code, size_t n);

// ---- the game's shader code, found by hash (read from Shaders/Shaders.arc.gz of the romfs folder)
bool shader_arc_load(const char *romfs);  // true: indexed (a few hundred ms; call from a worker thread)
const uint8_t *shader_arc_find(uint64_t hash, uint32_t *size);
int shader_arc_count(void);

// ---- key log: cache/shader_keys.txt, one pipeline per line
typedef struct { uint64_t vs, fs; uint8_t *vk, *fk, *pk; size_t nvk, nfk, npk; } ShaderKeyRec;
void shader_keys_init(size_t sk_size, size_t pk_size);  // sizes of ShaderKey / PipeKey: a file of other sizes is ignored
int shader_keys_count(void);
bool shader_keys_get(int i, ShaderKeyRec *r);  // the i-th record of the file as loaded at start (buffers are valid until exit)
// A pipeline the game built that the file doesn't have yet (appended; deduplicated)
void shader_keys_note(uint64_t vs, uint64_t fs, const void *vk, size_t nvk, const void *fk, size_t nfk, const void *pk, size_t npk);

// ---- progress of the prewarm (the "Preparing shaders N/M" line) and its skip switch
bool shader_prep_active(void);
void shader_prep_progress(int *done, int *total);
void shader_prep_skip(void);
bool shader_prep_skipped(void);
void shader_prep_set(bool active, int done, int total);

// ---- frame statistics (one line every 10 s, cumulative, and at exit): "[frames] ..."
void shader_prep_frame(void);  // once per presented frame
void shader_prep_stat_add(int which, uint64_t v);
enum { SPS_PROG_HIT, SPS_PIPE_HIT, SPS_PIPE_NEW, SPS_PROG_NEW, SPS_WAITS, SPS_WAIT_NS, SPS_CUTS, SPS_CUT_NS, SPS_PREP_PIPES, SPS_COUNT };
void shader_prep_summary(const char *why);
