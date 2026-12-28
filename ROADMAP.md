# What works, what does not, what is next

The words used here: **played** = people played it; **seen** = seen in the running game, mostly in scripted runs; **untested** = written, covered by unit tests at best.

## Works

| Area | State |
|---|---|
| The game on a Quest 3 / 3S in VR, standalone | Played on both. Quest 3: about 57 to 60 fps in Skyloft and in fights. Quest 3S: 60 fps in the measured scene, with 2,388 HD textures. Busy co-op scenes can dip to about 47 to 57 |
| Co-op between two headsets (Quest 3 and 3S), hosting and joining from the start screen | Played |
| First person with sword, shield and held items; aiming by pointing | Played |
| Ladders, vines and ropes in first person, easier balance on ropes | Seen |
| Boss key as a small lock and key at your hand | Solved and entered: Skyview, Earth Temple, Fire Sanctuary |
| Shared story, chests, small keys, rupees, shops; scenes and talks in step | Played or seen |
| Voices for talks, cutscenes, Fi, replies, signs and items | Played or seen; you make the voice pack yourself |
| Button names for Quest, Nintendo, Xbox, PlayStation, Steam and keyboard | Seen |
| HD textures on PC, phone and headset | Played |
| Two KAT treadmills, read by a PC or by the headset | Played; the sprint is untested |

## Known limits

**Co-op**
- A talk that both players are in and that costs or gives rupees may count twice, once per game. Shops are not affected. Take such talks alone.
- A player who only stands near a talk does not hear it.
- Two players, on one network. Some networks (hotels) keep their devices apart; a phone hotspot usually works.
- Both devices need the same version of this project.
- After the eye puzzle, the gate may close again when you come back to the room (not checked).

**VR**
- Climbing over a ledge is shown in third person.
- Boss key: in the Ancient Cistern it was solved but nobody has walked through yet; the Lanayru Mining Facility and the Sandship are untested. The setting `vr_key_mini` turns the small lock off.
- Dowsing starts where you look; other views that the game's own camera steers may still turn you.
- VR and co-op are made for game version 1.0.0 only.

**Voices**
- English only. A few dozen of the generated lines (gasps, noises, numbers) are likely to sound odd whatever you do; a few cutscene lines are longer than the scene gives them.

**Everything else**
- Seldom played parts of the game, long sessions and most boss fights in co-op have only been seen in scripted runs.
- The visual effects are off by default and too slow for the headsets.

## Next

1. Count rupees and rewards of a shared talk once.
2. Ledges in first person.
3. Test the two remaining boss doors, seeds, heart-piece chests and the treadmill sprint.
4. Faster streets of Skyloft on the headset (the processor is the limit there).
5. Pages turned by a cutscene should wait for a long voice line.
