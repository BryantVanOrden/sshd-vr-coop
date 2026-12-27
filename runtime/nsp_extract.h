// sshd-quest: the Android fork's in-app NSP/XCI decryptor (runtime/nsp_extract.c) is NOT included: it embeds a
// Nintendo title key. Players bring extracted exefs/ + romfs.bin (sshd/tools/extract_sshd.sh, their own keys on the
// PC). These stubs keep the fork's launcher code paths compiling and simply report "no ROM package".
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static inline bool nsp_is_rom(const char *path) { (void)path; return false; }
static inline bool nsp_find_in_dir(const char *dir, char *out_path, size_t out_path_sz) {
    (void)dir; (void)out_path; (void)out_path_sz; return false;
}
static inline bool nsp_extract(const char *nsp_path, const char *out_dir, const char *keys_path,
                               void (*progress)(float pct, const char *msg)) {
    (void)nsp_path; (void)out_dir; (void)keys_path; (void)progress; return false;
}
