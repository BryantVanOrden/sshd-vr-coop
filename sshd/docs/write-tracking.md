# Page write tracking on Linux / Android

The renderer keeps GPU copies of vertex and index data and skips texture hashing when it knows which guest pages the CPU wrote (`plat_written_pages`). Windows has `GetWriteWatch`. On Linux it is done with `mprotect` and SIGSEGV, because the Quest 3 kernel (5.10 arm64) has neither soft-dirty bits nor userfaultfd write-protect. Without it the Quest copied about 13 MB a frame in Skyloft; with it upload fell from 860 to 106 MB per 2 s, at about 23 faults a second.

Code: `runtime/platform/linux_write_track.inc`, users in `runtime/nvn/vulkan/exec.c` (`vc_*`) and `textures.c`. Device test: `sshd/tests/wt_test.sh`.

## Switches

| Env | Meaning |
|---|---|
| `LARECOMP_WRITE_TRACK=0` | no tracking (on by default only on Android; `=1` on desktop Linux needs `LARECOMP_VK_HOST_IMPORT=0`, untested) |
| `LARECOMP_VK_VCACHE=0` | no vertex cache |
| `LARECOMP_VK_VCACHE_STAGED=0` | no staged entries (`=1` on Windows with imports off) |
| `LARECOMP_VK_TEX_WATCH=0` | textures do not use it |
| `LARECOMP_VK_PROF=1` | the fps line shows faults, protects, queries |
| `LARECOMP_VK_VCACHE_VERIFY=1`, `LARECOMP_VK_TEX_VERIFY=1` | compare with guest memory; a miss is logged `STALE` |

## How it works

* One state byte per 4K guest page: clean (read-only) or written (read / write). A query reports non-clean pages and makes them clean (state first, then `mprotect`), and the caller copies after it, so no write is lost.
* A write to a clean page faults; the handler opens the page and marks it written, always both.
* Pages written again and again go "hot": left writable and reported at every query, retried after 32-255 queries.
* Used only while host memory imports are off (Quest, phones under 10 GB): on kernels before 5.19 an mprotect round trip on a pinned page would leave the GPU with the old page.
* Without imports, cache entries are "staged" (guest, upload memory, buffer) and refreshed at their first draw of a Vulkan submission.
* `plat_write_gen()` counts events after which a clean page may be reported again, so static geometry costs no query.

## Rules for new code

1. **The kernel does not fault for you.** `read()` / `pread()` into a clean guest page fails (EFAULT) or stops short. Put `plat_guest_write_begin` / `plat_guest_write_end` around any OS write to guest memory. `linux_compat.h` wraps `pread`, `read` and `fread` for C files including `platform.h`; `recv`, `ioctl`, C++ and Rust are not wrapped.
2. Changing guest memory without a store (`madvise`, `mmap` over it) must mark the pages (see `plat_decommit`).
3. Normal stores from any thread need nothing.
4. A query starts watching the pages: ask only about ranges you use.
5. After any change to the tracker run `SERIAL=<device> bash sshd/tests/wt_test.sh 40`. A race in an early handler showed there within a second and not in 10 minutes of play.

Costs on a Quest 3: a write fault 4 us, a query over 16 MB of clean pages about 1.5 us, re-protecting a lone page about 3 us.
