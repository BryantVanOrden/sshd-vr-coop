# Contributing

- **Never commit anything from the game**: dumps, `extracted/`, generated code (`generated*/`), built game libraries, text, sound, pictures of game files, saves, shaders, keys. (The one exception is the short demo material in `docs/media/`.) `.gitignore`
  covers the usual folders; look at `git status` before you commit. The same goes for texture packs, voices, and NVIDIA's or AMD's binaries.
- **Voices** are designed from descriptions. Do not add tools or references that imitate a real person's voice.
- **Code from other projects** needs a licence that fits MIT. Name the source in the file, in [sshd/PORTED.md](sshd/PORTED.md) and in [CREDITS.md](CREDITS.md). Code without a licence, or
  under the GPL, cannot go in; ideas and facts about the game can.
- Run `bash sshd/tests/run_tests.sh` before a pull request, and say what you saw in the running game and on which device.
- Try changes with a copy of your save (`LARECOMP_SAVE_DIR=<folder>`).
- In a bug report say the device, where in the game it happened, alone or in co-op, and attach `skyrecomp.log`. It can contain your player name and network addresses: look through it first.
