# Movies on Android

The game has two movies in its RomFS, both VP9 1920x1080 60 fps with Vorbis stereo: `THP/Demo01_01.webm` (188 s, the painted story at the title and at the
start of a new game) and `THP/Demo78_01.webm` (429 s, game footage in frames: by its pictures, the end credits). No other scene is a movie
(`Demo03_03` is not).

## Test switches

| variable | effect |
|---|---|
| `LARECOMP_MOVIE_SW=1` | use the software decoder |
| `LARECOMP_MOVIE_FAIL=1|2|3` | no decoder / gives up mid-film / fails at the start of the film |
| `LARECOMP_MOVIE_SWAP=THP/Demo78_01.webm` | play this film instead |
| `LARECOMP_MOVIE_LOG=1` | film time against the clock |

## How it works

`runtime/hle/movie.c` is the same code on all platforms. On Android its FFmpeg calls are answered by `runtime/hle/movie_ndk.h` (AMediaExtractor /
AMediaCodec: the hardware decoder, or Android's software decoder if that will not start). Picture helpers: `runtime/hle/movie_yuv.h`. The file is read
straight from the RomFS (or `romfs.bin`). A decoder that takes no input for 0.5 s or gives no picture for 4 s ends the movie; a movie no decoder opens has
no tracks. In VR a playing movie is shown on the flat screen.

The debug APK compiles libmain at -O0, so `CMakeLists.txt` builds `movie.c` alone with -O2 (without it the film ran at a fifth of its speed).

Tests: `sshd/tests/test_movie_yuv.c` (PC, in `run_tests.sh`) and `sshd/tests/android_movie_ndk.sh <serial>` (device; it makes its own clip from ffmpeg's
test pictures).

## Known limit

On a phone whose window is wider than 16:9 the game boxes the film to 16:9 inside the window. The side-by-side stereo preview then squeezes that whole
window into its 16:9 virtual screen, so the film looks narrower there. The Quest's window is 1920x1080 and the film fills it.
