ScriptName CompletePlanetSurveyNative Hidden Native

; Native functions provided by CompletePlanetSurvey.dll (SFSE). All are ref-free (no spawning,
; no teleport) unless noted, and crash-guarded at the Papyrus boundary (GuardedNative in Main.cpp).

Function DebugLog(string asMsg) global native

; ERROR-level sibling of DebugLog (spdlog::error — [E] in the SFSE log, never dropped by a level
; cap). Use for genuine script-side failures, e.g. ResolveEsmForm's missing / wrong-type pinned form.
Function DebugLogError(string asMsg) global native

; True only for a debug-mode DLL (xmake mode.debug, no NDEBUG). Ship / CI / releasedbg builds return
; false. Used to hide author-facing Debug.MessageBox result dialogs in player builds while still
; logging the outcome and showing a short toast.
bool Function IsDebugBuild() global native

; Mark a trait keyword as known for the planet (938333 PlayerKnowledge — the engine's own off-planet
; path). Drives survey %, the TRAITS panel and the galaxy map. Fires the trait progress event.
; FALLBACK ONLY since the H1 fix: MarkTraits now uses the game's own Planet.SetTraitKnown (same engine
; call) and adds the trait XP + SQ_PlanetTraitDiscovered event the game's script sends.
bool Function MarkTraitKnownForPlanet(Form akPlanet, Keyword akKeyword) global native

; GREEN a planet's flora/fauna (step 1 of 2): write the +0x21 scan flag / survey % for every authored
; species (read from Starfield.esm), keyed by the canonical id. No spawn, no scan. Returns species
; flagged (0 = no entry resolved — discover the planet first). Pair with BuildSpeciesMarkers for the
; full green. aiKind: 0 = both, 1 = flora (FLOR only), 2 = fauna (NPC_ only).
int Function TestDirectGreen(Form akPlanet, int aiKind) global native

; GREEN a planet's flora/fauna (step 2 of 2): build the slot+0x08 ESM-derived attribute-marker
; catalogue (genetics / reproduction / temperament / abilities) for each species, so the outline
; renders PROPERLY green (with info) after a reload — not the half-green a bare flag leaves. Returns
; species built. aiKind: 0 = both, 1 = flora (FLOR only), 2 = fauna (NPC_ only).
int Function TestBuildArray(Form akPlanet, int aiKind) global native

; "Instant Scan" toggle (GPOF 0x80E): true -> one hand scan completes a species (scan-count GMSTs = 1);
; false -> restores the values captured at load (vanilla scanning). Called only by _SyncInstantScan.
bool Function SetInstantScan(bool abEnabled) global native

; RESOURCES category (pure): mark the planet's attribute bits + resource scan flags via the
; ID_1016657 aggregator, EXCLUDING flora/fauna (species are greened only by the green path) and
; trait keywords. Fires the survey-complete event that drops the Survey Data slate at 100%.
int  Function MarkResourcesForPlanet(Form akPlanet, int aiDelta) global native

; Ensure a planet's knowledge entry exists (ref-free) via the engine discover ID_102650, so the
; subsequent ref-free writes (resources / species green) actually land on a NEVER-VISITED planet.
; ResolvePlanetSubobj is a pure lookup, so resources + green silently no-op until this runs. Also
; sets the surveyed bit, fires the Survey Data slate, and recurses moons. Returns 1 on success.
int  Function DiscoverPlanetEntry(Form akPlanet) global native

; Queue a deferred CompleteSurvey dispatch. The scan hook calls this instead of invoking CompleteSurvey
; directly so PlaceAtMe doesn't race with the active scanner UI. C++ polls the flag, waits until the
; scanner is closed + grace period, then dispatches Papyrus CompleteSurvey from a clean state.
Function QueueCompleteSurvey() global native

; Cancel a pending auto-complete-on-scan dispatch. A manual completion command calls this first so an
; explicit category command (e.g. CompletePlanet "traits") is not overridden by a queued
; _AutoCompleteCurrentPlanet -> CompletePlanet("all") from an earlier real scan.
Function CancelPendingAutoComplete() global native

; Tell the scan hook the Hand Scanner toggle just read as OFF (or did not resolve). The hook then
; skips its per-scan-tick Papyrus dispatch for ~10 seconds; the C++ poller clears the back-off the
; moment the Pause/Settings menu or a loading screen closes, so a changed toggle applies at once.
Function NoteHandScannerToggleOff() global native

; True when the plugin-file galaxy data (planet -> flora/fauna map) loaded well enough to tell barren
; worlds from living ones. False = Starfield.esm could not be read or the parse failed: the barren /
; galaxy sweeps must refuse, because "not in the map" would otherwise read as "lifeless".
bool Function IsGalaxyDataUsable() global native

; Planets the barren enumeration (the resources sweep AND the barren trait pass) must leave out this
; run. Native-side because the barren sweep runs in C++. NOTHING is excluded any more: survey-mission
; targets are completed like any other world and their missions finished by the script (see
; _FinishSurveyMissions in CompletePlanetSurveyQuest.psc). Every barren run still CLEARS the list;
; ExcludePlanet is kept bound but has no caller.
Function ClearExcludedPlanets() global native
Function ExcludePlanet(Form akPlanet) global native

; Issue #13 — re-entrancy gate. The native-side caches consumed BY INDEX across many frames
; (the chunked barren sweep, the barren/life finalize passes) are not safe under a second
; concurrent invocation, so every long-running completion entry point must acquire this gate
; before touching them and release it via EndRun on every exit. asRunName names the command/path
; and is recorded as the gate OWNER (reject/steal logs name who holds it). Returns the run's
; GENERATION token (> 0) = acquired, hold it and pass it to EndRun/IsRunActive; 0 = REJECTED —
; another run is active (and not stale) — the caller must bail out doing NO work.
; STUCK-GATE FAILSAFE: a gate held longer than several minutes is presumed abandoned (a Papyrus
; run that died mid-run without reaching EndRun — VM error, save-load, quit-to-menu) and is
; STOLEN with a logged WARN, so a stuck gate can never require a game restart to clear. The
; generation token is what makes the steal safe even when the presumption is WRONG (the old run
; was alive — e.g. the player sat on CompleteBarrenPlanets' modal intro popup past the timeout):
; the victim's late EndRun carries a superseded generation, mismatches, and is IGNORED instead of
; releasing the new owner's gate (the ABA race from the PR #25 review).
int Function TryBeginRun(string asRunName) global native

; Release the gate acquired by TryBeginRun — ONLY honoured when aiGeneration is still the current
; one (a mismatch means this run's gate was stolen or session-cleared; the call WARN-logs and does
; NOT release the new owner's gate). Call on EVERY exit path of a gated function (the
; *Core-function pattern in CompletePlanetSurveyQuest.psc makes this automatic for ordinary
; Papyrus early Returns — the gated wrapper always resumes after the Core call and calls EndRun
; next, regardless of which internal path Core took). asRunName is for logging only.
Function EndRun(int aiGeneration, string asRunName) global native

; True while the gate is held by exactly aiGeneration. The ungated _Complete*Core functions call
; this at entry as a FAIL-CLOSED guard: Cores are global (console-reachable via cgf) and would
; otherwise bypass the wrappers' gate — a Core refuses to run unless its caller holds the CURRENT
; gate generation.
bool Function IsRunActive(int aiGeneration) global native

; Issue #12 — whether the native call-site hook that is SUPPOSED to invoke CompleteSurveyIfEnabled
; (the Hand Scanner path, ID_52157 -> ID_97853) is actually armed this session. False means a
; sig-scan miss (or an install-time fault) left that hook unpatched on this game build — the SFSE
; log names it at ERROR and the player already saw a one-time notice at load; those load-time
; signals are the ONLY ones on a real miss (an unpatched hook never dispatches the handler, so
; flipping the toggle produces no further logging). The Settings toggle still reads/writes fine; it
; just has nothing to drive without the hook. This query exists as defense-in-depth for any future
; DIRECT invocation of the handler without the hook armed.
bool Function IsHandScannerHookInstalled() global native

; Same as IsHandScannerHookInstalled, for the Orbital Scanner / galaxy-map scan hook
; (ID_52173 -> ID_97853) that drives _GalaxyMapScanComplete.
bool Function IsOrbitalScannerHookInstalled() global native

; The form id of the planet/moon the player last scanned on the STAR MAP, captured by the galaxy-map
; scan hook. The poller dispatches _GalaxyMapScanComplete, which reads this to know which body to
; complete. Returns 0 if nothing is pending / the scanned target wasn't a planet.
int Function GetGalaxyScanPlanetFormId() global native

; Queue a repaint of the star-map selected-planet info panel. Called by _GalaxyMapScanComplete after
; it completes a galaxy-map-scanned body; the poller does the actual repaint next frame on the main
; thread (re-invokes the engine's own panel populate on the live StarMap menu), so the panel shows
; 100% in place without a manual deselect/reselect. No-op if the star map isn't open.
Function QueueStarMapRefresh() global native

; Phase 1 ENUMERATE (issue #9): collect every barren PNDT formId into the native work list and reset
; sweep/straggler/fault state. Does NOT discover or write any planet — pair with SweepBarrenChunk.
; abWriteResources is accepted for call-site compatibility (pass the same flag to each chunk).
; Returns the barren work-list size (cursor upper bound for SweepBarrenChunk).
int Function CompleteAllPlanetsSurveyData(bool abWriteResources) global native

; Phase 1 CHUNK (issue #9): process [aiStartIndex, aiStartIndex+aiCount) of the barren work list with
; the same per-planet semantics as the former monolithic sweep (guard → discover → write → post-check
; → conditional event → straggler/fault accounting). Fault streak spans chunks. Returns slots advanced
; (>=0; Papyrus: start += ret), or -1 if the consecutive-fault cap aborted (remaining already counted
; as notAttempted — break the drive loop). abWriteResources: TRUE writes attribute bits + resource
; flags; FALSE only records the barren world for the traits pass (no resource writes).
int Function SweepBarrenChunk(int aiStartIndex, int aiCount, bool abWriteResources) global native

; Attempted+succeeded count from the last Phase 1 (after chunks). Replaces the old
; CompleteAllPlanetsSurveyData return value for "scanned" log lines.
int Function GetSweepCompletedCount() global native

; Accessors over the planets the last CompleteAllPlanetsSurveyData sweep touched. Since issue #16
; the barren trait pass enumerates via EnumerateBarrenPlanets instead (decoupled from the sweep);
; these remain as the sweep's own attempted-set diagnostics surface.
int Function GetSweepPlanetCount() global native
int Function GetSweepPlanetFormIdAt(int aiIndex) global native

; Mop-up for one STRAGGLER planet (by form ID): re-write its survey state (attribute bits +
; species/resource flags — an idempotent restamp), then fire the survey-complete event ONLY on the
; not-complete -> complete transition this call (the C++ sweep fires the event itself for every
; planet it fully wrote in-frame; re-firing would inflate the un-deduped "Planets Fully Surveyed"
; statistic). Called from the bounded finalize retry passes across later frames/seconds — by then
; the sweep's asynchronous knowledge-entry creates have flushed. Returns 1 when the planet reads
; fully marked after this call (it is then REMOVED from the native straggler list, so later passes
; skip it), 0 when it is still unresolved (entry not ready — retry it) or the form didn't resolve.
; Fault-isolated per call: a caught fault returns 0 and leaves the planet queued for retry/report.
int Function FinalizeSweptPlanet(int aiFormId) global native

; The sweep's STRAGGLER set (issue #6): the exact planets Phase 1 could NOT fully write in-frame
; (async knowledge-entry create pending, or the per-planet body faulted). Same access pattern as the
; sweep list. FinalizeSweptPlanet removes a planet once resolved, so the list SHRINKS across retry
; passes — iterate it BACKWARDS (count-1 .. 0) so removals keep the remaining indices valid.
int Function GetStragglerCount() global native
int Function GetStragglerFormIdAt(int aiIndex) global native

; Post-retry failure report: counts the straggler-set planets whose survey state STILL reads
; incomplete after the bounded finalize passes. abLogErrors=true logs each one at ERROR (formId hex,
; planetId, editor id when available, and the failure MODE — form/id unresolved vs entry never
; created vs partial write) so failures are named, not just counted; pass false to re-read the count
; without duplicating the ERROR lines (the combined CompleteAllPlanets popup does this).
int Function ReportSweepFailures(bool abLogErrors) global native

; Barren worlds the last sweep never ATTEMPTED because its consecutive-fault cap aborted it early
; (0 on a healthy run). These are in neither the straggler list nor the failure report — the result
; popups surface this count so an aborted sweep is never silently under-reported.
int Function GetSweepNotAttemptedCount() global native

; Enumerate the UNIQUE life-bearing planets (those with flora/fauna). Call once, then iterate
; 0..count-1 via GetLifePlanetFormIdAt + Game.GetForm(...) as Planet. The galaxy sweep skips living
; worlds, so CompleteLifePlanets uses this list to reach their traits / resources / green.
int Function EnumerateLifePlanets() global native
int Function GetLifePlanetFormIdAt(int aiIndex) global native

; Enumerate the BARREN planets (no authored flora/fauna) — the exact same classification the
; resources sweep uses, as a standalone Count/At list (issue #16). This is what decouples a
; traits-only barren run from the resources sweep: it enumerates here instead of driving
; CompleteAllPlanetsSurveyData + SweepBarrenChunk just to populate the swept list, so it never
; touches the sweep/straggler caches. Same iteration pattern as the life list.
int Function EnumerateBarrenPlanets() global native
int Function GetBarrenPlanetFormIdAt(int aiIndex) global native

; Enumerate every planet/moon in akPlanet's STAR SYSTEM — all bodies sharing its parent star, from
; the plugin files' authored galaxy data (PNDT GNAM star id; multi-master remapped, so DLC systems
; resolve too). No engine offset involved; validated offline by the marker harness. Returns the
; member count (>= 1 on success — the anchor planet is always a member), or 0 when the planet is
; null / unknown to the map (the caller must refuse with an honest message, not half-run). Iterate
; 0..count-1 via GetSystemPlanetFormIdAt + Game.GetForm(...) as Planet.
int Function EnumerateSystemPlanets(Form akPlanet) global native
int Function GetSystemPlanetFormIdAt(int aiIndex) global native

; Parse a "resources,traits,fauna,flora" category string (base Papyrus can't split a string):
; returns true if the list contains asToken (case-insensitive) or the wildcard "all".
bool Function CategoryEnabled(string asCategoryList, string asToken) global native

; Validate a category string: true ONLY if every comma-separated token is a recognized option
; (resources/traits/fauna/flora/species/creatures/all) and at least one is present. A typo ("res",
; "creature") or empty string returns false, so a command can no-op cleanly instead of half-running.
bool Function CategoriesValid(string asCategoryList) global native
