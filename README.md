# How Many Frames Off? (Geode mod for Geometry Dash 2.2091)

By taiagoglazer.

When you die, this mod finds the closest frame where a click would have saved you and tells you how many frames early or late you were. It only shows close calls, within the frame window you pick (default 4).

## How it works

1. On every physics tick (240 per second) it saves a snapshot of your player. It's the same data practice-mode checkpoints use. It also records the player physics calls GD made that tick, and every click with its exact position inside the tick. That's how mid-tick clicks from Click Between Frames are handled.
2. When you die, it rewinds your player a little and replays those calls with your real clicks. A tick gets split wherever a click landed inside it. The mod first checks that the replay dies on the same tick you really did. If it doesn't, the replay can't be trusted and nothing is shown.
3. It tries three kinds of fixes: moving your whole last tap (cube, ball, orbs), moving only your last release (wave, ship, UFO holds), and moving only your last press. Each one moves one tick at a time until a replay survives, then narrows down to the exact fraction of a tick. The closest fix wins. That's where decimals like `7.21 frames late` or `release 1.40 frames early` come from.
4. If you didn't click near the death, it tries adding a tap or a hold. If you were still holding when you died, it tries adding a release. The popup says which one it found.

A result only shows if the replay with your real inputs dies on exactly the same tick you did.

The replay runs after you're already dead, so it can't change your attempt.

## Settings (Geode → How Many Frames Off? → settings)

| Setting | Default | What it does |
| --- | --- | --- |
| Enabled | on | Turns the popup on or off |
| Frame window | 4 | Only searches this many frames each way, and only shows misses this small (try 3, 4 or 5) |
| Frames per second | 240 | 240 counts GD physics ticks. Set it to your FPS to count rendered frames |
| Show frame meter | on | Row of boxes. The middle box is your click, the colored box is the click that would have worked |
| Popup time | 1.5 s | How long the popup stays up |
| Only show past % | 0 | No popup when you die before this percent |
| Show milliseconds | off | Says "17.4 ms late" instead of frames |
| Only show for runs of at least % | 0 | Counts from where you started: at 20, 40 to 54 shows nothing, 40 to 87 does |
| Show very far off | on | Turn off to hide the red "very far off" popup |
| Popup size | 1.0 | 0.5 to 2.0 |
| Search time limit | 1000 ms | The search stops here on very heavy levels and the popup says "about" |
| Level achievements | on | Saves an achievement when you get past a spot you were stuck on |
| Tries to count as stuck | 25 | How many runs without a new best make a spot count |
| Show why it can't measure | on | Shows a grey popup with the reason when a death can't be measured |

## Level achievements

The mod keeps your best run and the number of failed runs for every start (0% and each start position) on every level. When a run beats a best that held for enough tries, you get an achievement: `Wall broken` from 25 tries, `Stubborn` from 100, `Obsessed` from 500, `Touch grass` from 1000. Beating the level from 0% always counts.

A run that starts earlier and goes further also clears the walls inside it. Practice mode, platformer levels and noclip runs don't count. Your existing best on the level is taken into account, so you don't get achievements for progress you already had.

The rules are in `src/progress.hpp` and have tests:

```
g++ -std=c++20 test/progress_test.cpp -o progress_test && ./progress_test
```

## Limits

- The player and nearby objects are rewound, but level triggers aren't run again. If the replay can't match your real death, it says "can't measure" instead of guessing.
- Nothing is recorded after you die, so moving objects are assumed to keep going the same way.
- A replay counts as a survive if it lives about 0.2 s past where you died.
- It turns itself off in platformer levels.
- In duals both players are replayed. Normally one click moves both players, so a fix moves or adds the click for both. In 2-player mode only the dead player's clicks are changed.

## Build

You need the Geode SDK (`GEODE_SDK` set), CMake and Visual Studio. Keep the build folder on a short path, because MSVC fails on very long paths:

```powershell
cmake -S . -B C:\fcb -A x64
```

```powershell
cmake --build C:\fcb --config RelWithDebInfo
```

The `.geode` file goes into your Geode mods folder. Or push this folder to GitHub, and the workflow in `.github/workflows/build.yml` builds it for Windows, macOS and Android.

## License

MIT, see [LICENSE](LICENSE). The click splitting is adapted from Click Between Frames, see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
