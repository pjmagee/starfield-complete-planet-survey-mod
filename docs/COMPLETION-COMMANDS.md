# Complete Planet Survey: completion commands

Run from the console:

```
cgf "CompletePlanetSurveyQuest.<Command>" "<categories>"
```

`<categories>` is a comma-separated list of any of `resources`, `traits`, `fauna`, `flora`, or the wildcard `all`.

| Command | Which worlds | Example |
|---|---|---|
| `CompletePlanet` | the one you're standing on | `cgf "CompletePlanetSurveyQuest.CompletePlanet" "resources,traits,fauna,flora"` |
| `CompleteSystem` | every planet and moon in the current star system | `cgf "CompletePlanetSurveyQuest.CompleteSystem" "all"` |
| `CompleteBarrenPlanets` | every lifeless world (no flora or fauna) | `cgf "CompletePlanetSurveyQuest.CompleteBarrenPlanets" "resources,traits"` |
| `CompleteLifePlanets` | every world with life | `cgf "CompletePlanetSurveyQuest.CompleteLifePlanets" "resources,traits,fauna,flora"` |
| `CompleteAllPlanets` | the whole galaxy (barren + life) | `cgf "CompletePlanetSurveyQuest.CompleteAllPlanets" "all"` |

The surface is a scope x category grid: every command applies the same per-planet completion core to a different set of worlds (current planet, current system, barren galaxy, life galaxy, whole galaxy), each filtered by the same category strings.

`CompleteAllPlanets` runs the barren and life sweeps as one operation. It shows the immersive intro message once and presents a single combined result. The galaxy commands accept an internal flag to suppress per-sweep popups.

Pick exactly what to survey: `"traits"` alone, `"resources,traits"`, `"fauna,flora"`, `"all"`, etc.

## What each category does

- `resources`: surveys the planet's resources and writes its attribute bits plus resource scan flags. Pure: does not touch flora, fauna, or traits.
- `traits`: marks the planet's traits known (the engine's off-planet data path). Updates the survey percentage, the survey panel, and the star map. Pure data only.
- `fauna`: surveys the creatures. Completes only fauna scan state.
- `flora`: surveys the plants. Completes only flora scan state.
- `all`: all of the above.

Each category is strict. "resources" never touches species. "fauna" completes creatures only. "flora" completes plants only. "traits" only marks trait-known data.

## Behaviour notes

- Survey data (percentage, star map, survey panel, and `<Planet> Survey Data` rewards) is written instantly and durably on any selected world, including never-visited ones. It persists across reload.
- Visuals update on the next load only. Creatures and plants read as scanned and the in-world "0 of N SCANNED" trait pillars refresh when you re-enter a world or arrive at one completed remotely. There is no in-place or on-foot repaint.
- Galaxy commands are ref-free. `CompleteBarrenPlanets`, `CompleteLifePlanets`, and `CompleteAllPlanets` work from orbit, another system, or on foot. `CompletePlanet` requires you on the surface of the target world (exit your ship; not in an interior).
- `CompleteSystem` completes every body orbiting the current star — barren and life-bearing alike — for the chosen categories, ref-free (on foot or from orbit anywhere in the system). The system is resolved from the planet you are on or orbiting; in deep space (no current planet) the command refuses with a notification. DLC systems (for example Va'ruun'kai) work. Never-visited bodies are discovered as needed, which drops their Survey Data slates.
- Strict category purity is enforced. Each command checks the category string. An unknown or empty category is a clean no-op with a notification. `"resources"` on a life world leaves fauna and flora untouched. Pure `"fauna"` or `"flora"` does only that kind.
- `CompleteLifePlanets` discovers never-visited worlds as needed so that resources, fauna, and flora writes land. Discovery also drops the Survey Data slate for that world. `"traits"` alone is self-sufficient and does not trigger discovery.
- Barren worlds (no flora or fauna) are handled by `CompleteBarrenPlanets`. A lifeless rock earns its full survey from the environmental survey and still produces Survey Data even with no resources on it. Pure species categories (`fauna`/`flora`) on barren return early with nothing to do.
- `fauna` and `flora` are separate. `"fauna"` surveys creatures only. `"flora"` surveys plants only. Use `"fauna,flora"` or `"all"` for both.
- `CompletePlanet` applies the requested categories to the current world only. It cancels any pending auto-complete from the scan hook.

## Missions, quests and other things the game ties to scanning

The mod writes survey data directly, and the game hangs some quest logic on what a real scan sends. These are the rules the commands follow so that logic keeps working.

- **Mission-board survey missions are finished for you.** The game finishes a "Survey <planet>" mission only at the moment the planet reaches 100%, and only if your ship is at that planet. The mod does not rely on that: every command ends by calling the game's own mission-complete function for any accepted survey mission whose planet is fully surveyed. So `CompletePlanet` at the planet, `CompleteSystem`, the three galaxy commands and a star-map scan from anywhere all complete the mission and pay its reward. A mission left stuck by an older version (planet at 100%, mission still open) is finished the next time you run any completion command. One difference from playing it by hand: a mission planet completed while your ship is somewhere else also gives its Survey Data slate.
- **At an unfinished survey-mission planet, that planet goes first.** The game withholds the Survey Data slate and survey XP from every planet that completes while your ship is at an unfinished mission planet, whichever planet it was. So a system or galaxy command run from there completes the mission planet first, finishes the mission, waits for the game to close it, and only then does the other planets. It stops with a notification, without touching any other planet, in two cases: the categories you asked for do not bring the mission planet to 100% (for example `CompleteSystem "traits"`), or the planet is outside the command (a living world for `CompleteBarrenPlanets`, a barren one for `CompleteLifePlanets`). Run `CompletePlanet "all"` there, then run the command again. An Orbital Scanner scan of a different body is skipped while you are at an unfinished mission planet.
- **Habitability follows your ship.** When a planet reaches 100% the game decides "habitable" (the slate's value and the habitable-planets counter) from the planet your **ship** is at, not the planet that completed. That is the game's own behaviour; for planets completed remotely the result reflects where you were when you ran the command.
- **Trait missions.** Traits are discovered the way the game's own script does it: marked known, trait XP awarded, and the trait-discovered script event sent. An accepted "find a trait" mission whose system contains the trait completes when a command discovers it.
- **"Scan a creature" radiant quests** only listen for hand scans. After a command completes creatures on the planet you are on, the mod asks a running quest of that kind to re-check its target creature, which advances it when that species is now fully scanned. It needs one living target creature loaded nearby; otherwise the quest is left alone and one hand scan advances it.
- **Moons.** Discovering a never-visited planet uses the game's own routine, which also flags that planet's moons as discovered. Their survey data is only completed if the command's scope includes them.
- **Re-runs do nothing new.** A species that is already fully scanned is not written again and sends no scan event or XP, and a planet that was already at 100% does not send survey-complete again (no second slate, no extra "Planets Fully Surveyed").

## Settings toggles (Settings > Gameplay, all off by default)

| Toggle | FormID | Effect |
|---|---|---|
| Hand Scanner | `0x80C` | The first on-surface hand scan completes the whole world you're on. |
| Orbital Scanner | `0x80D` | A star-map scan completes that body; the info panel repaints in place. |
| Instant Scan | `0x80E` | One hand scan completes a plant or creature: the scan is recorded as the full number of scans the game requires. The game's own scan settings are never changed, and flipping the toggle changes nothing in your save; it only decides what your next scan adds. Read after every game load, whenever a loading screen closes, and whenever the Pause/Settings menu closes. Independent of the other two. |

**Instant Scan and the game's scan count.** Instant Scan means "scan it once, and it counts as the number of scans the game normally requires". The game does not store "fully scanned" for a species. It stores how many times you scanned it, and every time it works out a survey it compares that count with the number currently required (8 in the base game, fewer with perks). So the mod does not touch that requirement. While Instant Scan is on, a hook on the game's own scan routine (`ID_52157` calling its per-scan writer `ID_52158`) raises the step that one scan adds from 1 to whatever is still missing, and the game then does everything itself, as it would on the last of 8 real scans: the count, the percentage, scan XP, the scanner details, the scan event, Statistics and the survey check. The save ends up with the same data as if you had scanned it 8 times, so nothing depends on the toggle or on the mod staying installed, and switching the toggle on or off cannot change any survey percentage. Older versions worked differently: v1.6.0 lowered the game's requirement to 1 for everyone, so a species "completed" there is stored with a count of 1 and reads as partly scanned under the real requirement. Those saves are repaired automatically: after each game load, loading screen and Pause/Settings close the mod raises any such count to the normal requirement, silently (no XP, event or Statistics). Log lines: `InstantScanHook: installed ...` at startup, `InstantScan: planet … scan count 0 -> 8 in this one scan` per scan, and `InstantScanRepair: …` for the old-save repair.

## Natives backing this

- `CategoryEnabled(csv, token)`: case-insensitive check whether the list contains the token (or `all`).
- `CategoriesValid(csv)`: returns true only for recognized tokens with at least one present. Used to reject typos cleanly.
- `EnumerateLifePlanets()` / `GetLifePlanetFormIdAt(i)`: list of unique life-bearing worlds for the life sweep.
- `EnumerateBarrenPlanets()` / `GetBarrenPlanetFormIdAt(i)`: standalone list of lifeless worlds (the same classification the resources sweep uses). This is what a traits-only barren run iterates, so it no longer depends on the resources sweep populating state.
- `EnumerateSystemPlanets(planet)` / `GetSystemPlanetFormIdAt(i)`: every body sharing the planet's parent star, from the plugin files' authored galaxy data (no engine offsets; validated offline).
- `DiscoverPlanetEntry(planet)`: ref-free discover (ID_102650) so resources and species state can be written on never-visited worlds.
- `MarkResourcesForPlanet`, `MarkTraitKnownForPlanet` (fallback only; traits go through the game's `Planet.SetTraitKnown`), `TestDirectGreen` / `TestBuildArray` (the production species path), `CompleteAllPlanetsSurveyData`, and the sweep accessors.
- `IsGalaxyDataUsable()`: false when the plugin-file planet data could not be read; the galaxy commands refuse instead of guessing which worlds are barren.
- `ClearExcludedPlanets()` / `ExcludePlanet(planet)`: planets the barren run leaves out. Nothing is excluded any more (survey-mission planets are completed and their missions finished); each barren run only clears the list.
- `NoteHandScannerToggleOff()`: tells the scan hook the Hand Scanner toggle is off so it stops dispatching for a few seconds.

Natives that write the knowledge database, read the game's form map or change game settings are bound **not** tasklet-callable, like the game's own `SetTraitKnown` / `SetScanned`, so they run where the game runs its own. Natives that only touch the mod's own state stay callable from script worker threads.

## Status

Shipped in **v1.2.0**; `CompleteSystem` and the decoupled traits-only enumeration added by issue #16 (unreleased). Commands write survey data instantly and durably for the chosen categories and worlds. On-surface scanned outlines and trait pillars update on the next area load. The five commands plus category strings are the public surface. Internal RE probe names remain on the native surface for the species path; the old scaffolding commands were removed from the scripts.
