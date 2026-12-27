# Co-op from the command line: PC host, phone guest

The menus are the normal way ([coop-together.md](coop-together.md)). This is the manual setup.

1. Same LAN. The host listens on UDP 47800. With the Windows firewall on, allow inbound UDP 47800 (and 47801 for discovery).
2. **Host (PC):** `LARECOMP_COOP=host`, `LARECOMP_COOP_ROLE=link`, then start `build/skyrecomp.exe`.
3. **Guest (phone):** write `sshd.env` into the app's data folder with `LARECOMP_COOP=join:192.168.1.20`, `LARECOMP_COOP_ROLE=zelda` and, if wanted,
   `LARECOMP_COOP_DATA=<data>/coopdata` (rule tables pushed from `sshd/coop/data`). Then launch the app.
4. **World for the guest** (optional): `adb -s <serial> push <host save>/save_0/wiiking2.sav <data>/world_host.sav`, `chmod 666`, and add
   `LARECOMP_COOP_WORLD=<data>/world_host.sav` to `sshd.env`. The guest's original is kept as `wiiking2.sav.before-join`.

Test input scripts: `sshd/tests/input_coop2_host.txt` / `input_coop2_guest.txt`.
