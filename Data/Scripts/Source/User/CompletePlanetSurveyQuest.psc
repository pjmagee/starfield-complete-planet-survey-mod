ScriptName CompletePlanetSurveyQuest

; Console completion commands (category string: comma-separated resources, traits, fauna, flora — or "all"):
;   cgf "CompletePlanetSurveyQuest.CompletePlanet" "resources,traits,fauna,flora"
;   cgf "CompletePlanetSurveyQuest.CompleteSystem" "all"       ; every body in the CURRENT star system
;   cgf "CompletePlanetSurveyQuest.CompleteBarrenPlanets" "resources,traits"
;   cgf "CompletePlanetSurveyQuest.CompleteLifePlanets" "all"
;   cgf "CompletePlanetSurveyQuest.CompleteAllPlanets" "all"   ; whole galaxy (barren + life)
;
; The surface is a SCOPE x CATEGORY grid (issue #16), not hand-written per-combination commands:
; every command is a thin gated wrapper over the same per-planet core (_CompletePlanetForm — data /
; traits / species-green per category) fed by a scope enumerator (current planet | current system |
; barren galaxy | life galaxy | whole galaxy).
;
; CompletePlanet — current planet only (player must be on-surface). CompleteSystem — every planet/
; moon around the current star (ref-free; anchored on the planet you're on or orbiting).
; CompleteBarrenPlanets — ref-free galaxy sweep for lifeless worlds. CompleteLifePlanets —
; life-bearing worlds. CompleteAllPlanets — both sweeps, the entire galaxy in one command. (See each
; function's notes.)
;
; Auto-complete on scan: Settings > Gameplay toggle (CompleteSurveyIfEnabled queues native dispatch;
; C++ poller runs _AutoCompleteCurrentPlanet after the scanner closes).
;
; Issue #13 — re-entrancy gate: CompletePlanet/CompleteSystem/CompleteBarrenPlanets/
; CompleteLifePlanets/CompleteAllPlanets and the two auto-complete dispatch targets (_AutoCompleteCurrentPlanet,
; _GalaxyMapScanComplete) all acquire CompletePlanetSurveyNative.TryBeginRun(...) before doing any
; work and release it via EndRun(gen, ...) on every exit, so a second invocation (manual re-run, or
; an auto-scan firing mid-sweep) is CLEANLY REJECTED instead of interleaving with an in-flight run
; and corrupting the native-side caches the chunked sweeps walk by index across frames. TryBeginRun
; returns a GENERATION token (0 = rejected): EndRun/IsRunActive only honour the CURRENT generation,
; so a run whose gate was stolen (stuck-run timeout — see CompletePlanetSurveyNative.psc) cannot
; release the new owner's gate when it wakes (the ABA race from the PR #25 review). Public commands
; reject with a player-visible Debug.Notification + a log line; the two auto-complete paths log-only
; and their scan is SKIPPED outright (the pending flag was already consumed — dropped, not
; re-queued). CompleteAllPlanets acquires ONE gate for both sweeps and drives them via the ungated
; _Complete*Core functions — calling the gated public wrappers from inside an already-gated run
; would immediately reject itself (the gate is one process-wide flag, not per-caller-reentrant).
; Every _Complete*Core validates the caller's generation at entry (fail-closed): Cores are global
; and console-reachable via cgf, which would otherwise bypass the gate.

;=================================================================================================
; PINNED ESM FORMIDS (issue #12) — every literal FormID this mod reads from Data/CompletePlanetSurvey.esm
; is centralized HERE, in ONE place, as named accessor functions (Papyrus has no const/global cross-
; script constant — a plain "int Property X = 0x807 AutoReadOnly" isn't usable here either, since
; every caller is a `global` static function with no bound object instance to hold it). Every call
; site below goes through these + ResolveEsmForm() instead of a bare Game.GetFormFromFile(0x80C, ...)
; literal, so there is exactly one place to update if the ESM is ever regenerated.
;
; Creation Kit REASSIGNS FormIDs on every save of a master, and CK can't edit a master in place — so
; a CK regen of CompletePlanetSurvey.esm can silently SHIFT every one of these ids. See
; docs/ESM-BINARY-EDIT-CHECKLIST.md for the safe (non-CK, FormID-preserving) way to add a NEW record
; to the master, and verify all FOUR ids below in xEdit/SF1Edit after any CK regen regardless.
;
; FAILURE POLICY when a pinned form can't be resolved — either NOT FOUND (ResolveEsmForm returns
; None) or WRONG TYPE (the form resolved but the cast failed: the classic renumbered-FormID case,
; where the id now points at some OTHER record — worse than missing, because nothing else notices):
;   - Settings TOGGLES (GPOF) are FAIL-CLOSED: the caller treats both failures the same as "off",
;     since we cannot safely assume the player's intended value. The toggle becomes an inert no-op —
;     never a crash, never a guess — until the ESM is fixed. (ResolveEsmToggle wraps both checks.)
;   - The cosmetic intro MESSAGE is FAIL-OPEN: the underlying sweep/completion still runs; only the
;     immersive popup is skipped. A player never loses functionality over a missing flavor popup.
;   Both failure modes LOG a clear, named ERROR (DebugLogError -> spdlog error) — the old asymmetry
;   (the message form failed silently while the toggles logged) is gone; every pinned form logs the
;   same way, for missing AND wrong-type alike.
;=================================================================================================
int Function _FormId_RecallMessage() global
    Return 0x807   ; MESG CPSRecallMessage — CompleteBarrenPlanets' immersive intro popup (cosmetic)
EndFunction

int Function _FormId_HandScannerToggle() global
    Return 0x80C   ; GPOF CPSScanAutoComplete — Settings > Gameplay "Hand Scanner" toggle
EndFunction

int Function _FormId_OrbitalScannerToggle() global
    Return 0x80D   ; GPOF CPSGalaxyMapScan — Settings > Gameplay "Orbital Scanner" toggle
EndFunction

int Function _FormId_InstantScanToggle() global
    Return 0x80E   ; GPOF CPSInstantScan — Settings > Gameplay "Instant Scan" toggle (default off)
EndFunction

; Resolve-or-log helper (issue #12): the ONE place every pinned FormID above is actually looked up.
; asDebugName should name what the form IS, not just repeat the hex, so the log line is self-
; explaining without cross-referencing this file (e.g. "GPOF CPSScanAutoComplete (Hand Scanner
; toggle, 0x80C)"). Failures log at real ERROR level via the DebugLogError native (spdlog::error),
; so they read as [E] in the SFSE log and survive any level filtering.
Form Function ResolveEsmForm(int aiFormId, string asDebugName) global
    Form f = Game.GetFormFromFile(aiFormId, "CompletePlanetSurvey.esm")
    If f == None
        CompletePlanetSurveyNative.DebugLogError("ResolveEsmForm: '" + asDebugName + "' not found in CompletePlanetSurvey.esm — ESM missing, not enabled, or FormID reassigned by a CK regen (verify in xEdit; see docs/ESM-BINARY-EDIT-CHECKLIST.md)")
    EndIf
    Return f
EndFunction

; Toggle-flavored wrapper: resolve AND cast to GameplayOption, logging a named error on EITHER
; failure. The wrong-type branch matters (issue #12 review): a renumbered FormID that now points at
; some other record resolves non-None but casts to None — without this log that's a silent Return,
; exactly the failure mode the checklist warns about. Returns None on any failure (fail-closed).
GameplayOption Function ResolveEsmToggle(int aiFormId, string asDebugName) global
    Form f = ResolveEsmForm(aiFormId, asDebugName)   ; logs the not-found case itself
    If f == None
        Return None
    EndIf
    GameplayOption opt = f as GameplayOption
    If opt == None
        CompletePlanetSurveyNative.DebugLogError("ResolveEsmToggle: '" + asDebugName + "' resolved but is NOT a GameplayOption — FormID renumbered to a different record type? (verify in xEdit; see docs/ESM-BINARY-EDIT-CHECKLIST.md)")
    EndIf
    Return opt
EndFunction


;=================================================================================================
; VANILLA QUEST SCRIPTS the completion has to keep in step with (review H1 / H2 / M4, 2026-12-05).
; The mod writes survey DATA directly; the game's own scripts hang quest logic off the EVENTS a real
; scan produces. These helpers reach the few vanilla quest objects involved, by their Starfield.esm
; FormIDs (verified against every installed master). Everything here is FAIL-OPEN and logged: if a
; form does not resolve, the completion still runs and only the quest courtesy is skipped.
;   SQ_Parent 0x0007092C (SQ_ParentScript)      — trait discovery XP + the SQ_PlanetTraitDiscovered event
;   MB_Parent 0x00015300 (MissionParentScript)  — the mission-board survey missions (surveyQuests)
;   RQ_Settlement_Scan_01 0x0004B959 / RQ_OE_Scan_01 0x001B2D89 (rq_scancreaturesscript)
;=================================================================================================
SQ_ParentScript Function _SQParent() global
    SQ_ParentScript sq = Game.GetFormFromFile(0x0007092C, "Starfield.esm") as SQ_ParentScript
    If sq == None
        CompletePlanetSurveyNative.DebugLogError("_SQParent: SQ_Parent (0x0007092C, Starfield.esm) did not resolve as SQ_ParentScript — trait XP / trait-discovered events are skipped")
    EndIf
    Return sq
EndFunction

MissionParentScript Function _MBParent() global
    MissionParentScript mp = Game.GetFormFromFile(0x00015300, "Starfield.esm") as MissionParentScript
    If mp == None
        CompletePlanetSurveyNative.DebugLogError("_MBParent: MB_Parent (0x00015300, Starfield.esm) did not resolve as MissionParentScript — survey-mission protection is OFF for this run")
    EndIf
    Return mp
EndFunction

; SURVEY MISSIONS ("Survey <planet> in <system>", mission boards) — the mod FINISHES them (owner's
; direction 2026-12-06: "our mod SHOULD WORK for these quests"; this replaces the first H2 fix, which
; skipped the target planets and refused to run with the ship at one).
; What the game does (MissionSurveyQuestScript / MissionQuestScript / SQ_ParentScript, base sources):
;   - A survey mission completes ONLY inside its OnPlayerPlanetSurveyComplete handler, and only if the
;     SHIP is at the target planet when that one-shot event arrives. A target that reaches 100% with
;     the ship elsewhere leaves the mission unfinishable by the game.
;   - MissionQuestScript.MissionComplete() is the public function that handler calls. It is latched
;     (PlayerAcceptedQuest && !PlayerFailedQuest && !PlayerCompletedQuest, under the mission's own
;     LockGuard), so a second call — ours racing the game's handler — pays nothing twice. It sets the
;     completion stage (the reward) and stops the quest. It waits ~1 s inside when the game is not paused.
;   - SQ_Parent.CheckCompletePlanetSurvey stamps a completed planet's reward as given and THEN skips the
;     Survey Data slate + survey XP while MB_Parent.IsPlanetSurveyTarget(playerShip) is true. It tests
;     where the SHIP is, not which planet completed.
; So:  (a) every command ends with _FinishSurveyMissions: any accepted mission whose target planet is
;          at 100% gets MissionComplete(). That covers a target completed from afar, and un-sticks a
;          mission whose target an older version of the mod (or anything else) completed remotely.
;      (b) a command that reaches OTHER planets first settles the mission planet the ship is at
;          (_ShipMissionBlocksRun): complete it, finish the mission, wait until the game no longer
;          counts the ship as "at a mission target", and only then touch the other planets — so they
;          keep their slates. It stops (and says why) only when it cannot finish that planet: the
;          planet is outside the command's scope, or the requested categories do not reach 100%.
; Slates: a target completed with the ship ELSEWHERE also gets its Survey Data slate (the ship is not
; at a target, so the game does not withhold it). Seen in game with the ship AT the target too
; (Kapteyn I, 2026-12-06): the game's slate check can run after the mission has already stopped.
; "The ship" is the one the game's scripts test — SQ_Parent's PlayerShip alias, the ship being flown,
; which is not always the home ship (SQ_PlayerShipScript: "usually ... but not always"). See _MissionShip.
; Fail-open: MB_Parent not resolving (logged by _MBParent) means no mission handling, never a block.
bool Function _IsOpenSurveyMission(MissionSurveyQuestScript akMission) global
    Return akMission != None && akMission.IsRunning() && akMission.PlayerAcceptedQuest && !akMission.PlayerCompletedQuest && !akMission.PlayerFailedQuest
EndFunction

Planet Function _SurveyMissionTarget(MissionSurveyQuestScript akMission) global
    LocationAlias targetAlias = akMission.TargetPlanetLocation
    If targetAlias == None
        Return None
    EndIf
    Location targetLoc = targetAlias.GetLocation()
    If targetLoc == None
        Return None
    EndIf
    Return targetLoc.GetCurrentPlanet()
EndFunction

; The ship the game's survey scripts test (SQ_Parent.PlayerShip — the ship currently flown, e.g. a
; captured one); the home ship only when that alias is empty or SQ_Parent did not resolve.
SpaceshipReference Function _MissionShip() global
    SpaceshipReference ship = None
    SQ_ParentScript sq = _SQParent()
    If sq != None && sq.PlayerShip != None
        ship = sq.PlayerShip.GetShipRef()
    EndIf
    If ship == None
        ship = Game.GetPlayerHomeSpaceShip()
    EndIf
    Return ship
EndFunction

; The accepted, still-open survey mission whose target is the planet the ship (or the player) is at.
MissionSurveyQuestScript Function _SurveyMissionAtShip(MissionParentScript akParent) global
    MissionSurveyQuestScript[] qs = akParent.surveyQuests
    If qs == None
        Return None
    EndIf
    Planet shipPlanet = None
    SpaceshipReference ship = _MissionShip()
    If ship != None
        shipPlanet = ship.GetCurrentPlanet()
    EndIf
    Planet playerPlanet = Game.GetPlayer().GetCurrentPlanet()
    int i = 0
    While i < qs.Length
        MissionSurveyQuestScript q = qs[i]
        If _IsOpenSurveyMission(q)
            Planet tp = _SurveyMissionTarget(q)
            If tp != None && (tp == shipPlanet || tp == playerPlanet)
                Return q
            EndIf
        EndIf
        i += 1
    EndWhile
    Return None
EndFunction

; (a) Finish every accepted survey mission whose target planet is fully surveyed. Returns how many
; were handed to the game's MissionComplete(). Each call blocks ~1 s (the game's own wait). Safe to
; call at any time and from any command: the game's function is latched (see the block above).
int Function _FinishSurveyMissions(string asCommand) global
    MissionParentScript mp = _MBParent()
    If mp == None
        Return 0
    EndIf
    MissionSurveyQuestScript[] qs = mp.surveyQuests
    If qs == None
        Return 0
    EndIf
    int finished = 0
    int i = 0
    While i < qs.Length
        MissionSurveyQuestScript q = qs[i]
        If _IsOpenSurveyMission(q)
            Planet tp = _SurveyMissionTarget(q)
            If tp != None && tp.GetSurveyPercent() >= 1.0
                CompletePlanetSurveyNative.DebugLog("SurveyMission: " + asCommand + " — " + q + " targets " + tp + ", which is fully surveyed -> calling the game's MissionComplete() (reward + quest shutdown are the game's own)")
                q.MissionComplete()
                If q.PlayerCompletedQuest
                    CompletePlanetSurveyNative.DebugLog("SurveyMission: " + q + " completed (PlayerCompletedQuest=True, running=" + q.IsRunning() + ")")
                    finished += 1
                Else
                    CompletePlanetSurveyNative.DebugLogError("SurveyMission: " + q + " did NOT complete — MissionComplete() returned with PlayerCompletedQuest still False (accepted=" + q.PlayerAcceptedQuest + " failed=" + q.PlayerFailedQuest + ")")
                EndIf
            EndIf
        EndIf
        i += 1
    EndWhile
    Return finished
EndFunction

; Is akPlanet in the plugin-file life-planet list? (Scope test for the barren / life commands; only
; used in the rare ship-at-a-mission-planet case. Rebuilds the life enumeration — callers enumerate
; their own work list afterwards, per the enumerate-first invariant.)
bool Function _IsLifePlanet(Planet akPlanet) global
    int target = akPlanet.GetFormID()
    int n = CompletePlanetSurveyNative.EnumerateLifePlanets()
    int i = 0
    While i < n
        If CompletePlanetSurveyNative.GetLifePlanetFormIdAt(i) == target
            Return True
        EndIf
        i += 1
    EndWhile
    Return False
EndFunction

; (b) Settle the survey mission at the SHIP's planet before a command touches other planets.
; aiScope: 0 = the mission planet is always in the command's scope (system / whole galaxy),
;          1 = barren worlds only, 2 = life worlds only, -1 = never complete it from here (the
;          star-map auto-complete of ANOTHER body — completing the planet you are at because you
;          scanned a different one would be a surprise).
; Returns True when the caller must STOP (the player has been told why, unless abNotify=false);
; False when the ship is not at a survey-mission target (any more) and the run may go on.
bool Function _ShipMissionBlocksRun(string asCategories, string asCommand, int aiScope, int aiGeneration, bool abNotify = true) global
    MissionParentScript mp = _MBParent()
    If mp == None
        Return False
    EndIf
    SpaceshipReference ship = _MissionShip()
    MissionSurveyQuestScript q = _SurveyMissionAtShip(mp)
    If q == None && (ship == None || !mp.IsPlanetSurveyTarget(ship))
        Return False   ; the normal case: no survey mission where the ship is
    EndIf
    If q != None
        Planet target = _SurveyMissionTarget(q)
        If target.GetSurveyPercent() < 1.0
            bool inScope = (aiScope == 0)
            If aiScope == 1
                inScope = !_IsLifePlanet(target)
            ElseIf aiScope == 2
                inScope = _IsLifePlanet(target)
            EndIf
            If !inScope
                CompletePlanetSurveyNative.DebugLog(asCommand + ": STOPPED, nothing changed — the ship is at survey-mission planet " + target + " (" + q + "), which this command does not cover. Other planets completed from here would lose their Survey Data slates (the game withholds them while the ship is at a mission target). Complete this planet first (CompletePlanet, all categories).")
                If abNotify
                    Debug.Notification("You are at a survey mission planet. Complete this planet first, then run this again.")
                EndIf
                Return True
            EndIf
            ; Mission planet first: the ship is here, so the game's own handler completes the mission
            ; when the planet reaches 100% (and _FinishSurveyMissions below makes sure of it).
            Planet playerPlanet = Game.GetPlayer().GetCurrentPlanet()
            CompletePlanetSurveyNative.DebugLog(asCommand + ": the ship is at survey-mission planet " + target + " (" + q + ") — completing it first so the mission finishes before any other planet is touched")
            float pct = _CompletePlanetForm(target, asCategories, target != playerPlanet)
            If pct < 1.0 && target != playerPlanet
                Utility.Wait(1.0)   ; a never-visited body's knowledge entry is created asynchronously
                pct = _CompletePlanetForm(target, asCategories, false)
            EndIf
            If pct < 1.0
                CompletePlanetSurveyNative.DebugLog(asCommand + ": STOPPED after the mission planet — categories [" + asCategories + "] left " + target + " at " + (pct * 100) as int + "%, so the mission is still open and the ship still counts as at a mission target. No other planet was touched (they would lose their Survey Data slates). Complete this planet first (CompletePlanet, all categories).")
                If abNotify
                    Debug.Notification("Stopped at this survey mission planet: finish it first (Complete Planet, all), then run this again.")
                EndIf
                Return True
            EndIf
        EndIf
        _FinishSurveyMissions(asCommand)
    EndIf
    ; The game's own test decides when the other planets are safe: wait (bounded) for the finished
    ; mission to shut down. Utility.Wait only runs once the console / menus are closed, like every
    ; other wait in these commands.
    int tries = 0
    While ship != None && mp.IsPlanetSurveyTarget(ship) && tries < 20
        Utility.Wait(0.5)
        tries += 1
    EndWhile
    If ship != None && mp.IsPlanetSurveyTarget(ship)
        CompletePlanetSurveyNative.DebugLogError(asCommand + ": STOPPED — the game still counts the ship as at a survey-mission target after the mission was completed (waited " + tries + " x 0.5 s). No other planet was touched.")
        If abNotify
            Debug.Notification("The survey mission here did not close. Nothing else was changed. Check the SFSE log.")
        EndIf
        Return True
    EndIf
    If !CompletePlanetSurveyNative.IsRunActive(aiGeneration)
        CompletePlanetSurveyNative.DebugLog(asCommand + ": gate lost while finishing the survey mission at the ship's planet — aborting without touching the caches")
        Return True
    EndIf
    CompletePlanetSurveyNative.DebugLog(asCommand + ": survey mission at the ship's planet is finished (ship no longer at a mission target) — continuing with the rest of the run")
    Return False
EndFunction

; M4: the "scan a creature" radiant quests (rq_scancreaturesscript) advance ONLY inside their
; OnPlayerScannedObject handler — an event only the hand-scanner UI sends, never the mod. If the mod
; just completed the quest's target species on this planet, the quest would never hear about it. Ask
; the quest's OWN public UpdatePercentKnown to re-read one of its target creatures: at 100% it sets
; its completion stage, exactly what its handler does after a real final scan. Only a LIVING target is
; used (the function also sets a "scanned dead" stage for a dead ref). Current planet only.
Function _NudgeScanCreatureQuest(int aiFormId, string asName) global
    rq_scancreaturesscript rq = Game.GetFormFromFile(aiFormId, "Starfield.esm") as rq_scancreaturesscript
    If rq == None
        CompletePlanetSurveyNative.DebugLogError("ScanQuest[" + asName + "]: form did not resolve as rq_scancreaturesscript — skipped")
        Return
    EndIf
    If !rq.IsRunning()
        Return   ; not active -> nothing to keep in step
    EndIf
    int doneStage = rq.StageToSetOnCompletelyScanned
    If rq.GetStageDone(doneStage)
        Return   ; already advanced
    EndIf
    RefCollectionAlias targetRefs = rq.ScanTargets
    ObjectReference probe = None
    If targetRefs != None
        int n = targetRefs.GetCount()
        int i = 0
        While i < n && probe == None
            Actor candidate = targetRefs.GetAt(i) as Actor
            If candidate != None && !candidate.IsDead()
                probe = candidate
            EndIf
            i += 1
        EndWhile
    EndIf
    If probe == None
        CompletePlanetSurveyNative.DebugLog("ScanQuest[" + asName + "]: running, but it has no living target creature to check — left alone (hand scan one of its targets to advance it)")
        Return
    EndIf
    float known = probe.GetPercentageKnown()
    If known >= 1.0
        CompletePlanetSurveyNative.DebugLog("ScanQuest[" + asName + "]: target species is fully known after this completion, and the quest only hears hand scans -> calling its own UpdatePercentKnown (sets its stage " + doneStage + ")")
        rq.UpdatePercentKnown(probe, false)
    Else
        CompletePlanetSurveyNative.DebugLog("ScanQuest[" + asName + "]: running, target species " + (known * 100) as int + "% known — left alone")
    EndIf
EndFunction

Function _NudgeScanCreatureQuests() global
    _NudgeScanCreatureQuest(0x0004B959, "RQ_Settlement_Scan_01")
    _NudgeScanCreatureQuest(0x001B2D89, "RQ_OE_Scan_01")
EndFunction

; STATISTICS EVIDENCE. The character-sheet counters a completion can move, read before and after so
; the SFSE log shows the exact change (nobody has to note numbers down in the Statistics menu). The
; game's own handlers update them while the natives run, so the "after" read is taken once the step
; has returned. Order: Planets Fully Surveyed, Planets Scanned, Flora Fully Scanned, Fauna Fully
; Scanned, Unique Creatures Scanned.
int[] Function _StatsSnapshot() global
    int[] stats = new int[5]
    stats[0] = Game.QueryStat("Planets Fully Surveyed")
    stats[1] = Game.QueryStat("Planets Scanned")
    stats[2] = Game.QueryStat("Flora Fully Scanned")
    stats[3] = Game.QueryStat("Fauna Fully Scanned")
    stats[4] = Game.QueryStat("Unique Creatures Scanned")
    Return stats
EndFunction

string Function _StatDelta(string asName, int aiBefore, int aiAfter) global
    Return asName + " " + aiBefore + " -> " + aiAfter + " (+" + (aiAfter - aiBefore) + ")"
EndFunction

Function _LogStatsDelta(string asTag, int[] akBefore) global
    int[] now = _StatsSnapshot()
    CompletePlanetSurveyNative.DebugLog("Stats[" + asTag + "]: " + _StatDelta("Planets Fully Surveyed", akBefore[0], now[0]) + ", " + _StatDelta("Planets Scanned", akBefore[1], now[1]) + ", " + _StatDelta("Flora Fully Scanned", akBefore[2], now[2]) + ", " + _StatDelta("Fauna Fully Scanned", akBefore[3], now[3]) + ", " + _StatDelta("Unique Creatures Scanned", akBefore[4], now[4]))
EndFunction

; Green a planet's flora/fauna REF-FREE (no spawning) — the standard species-completion path for every
; command. Writes the scan-flag (+0x21 / survey %) for every authored species, then builds the slot+0x08
; attribute-marker catalogue (genetics / reproduction / temperament / abilities, all derived from
; Starfield.esm). Works on the current planet AND on a remote planet by form id, as long as the planet's
; knowledge entry is materialized (the caller marks resources/traits first, which resolves it). Returns
; species scan-flagged. aiKind: 0 = both, 1 = flora only (FLOR), 2 = fauna only (NPC_) — so "fauna"/"flora"
; green only that kind. (The two native calls are the production green path; their TestDirectGreen/
; TestBuildArray names are historical — they were the RE probes that became the real method.)
int Function _GreenPlanet(Form planetForm, int aiKind) global
    int flags = CompletePlanetSurveyNative.TestDirectGreen(planetForm, aiKind)   ; +0x21 survey flags + create slots
    CompletePlanetSurveyNative.TestBuildArray(planetForm, aiKind)                ; slot+0x08 attribute catalogue
    If flags < 0
        flags = 0
    EndIf
    Return flags
EndFunction

; Map a category string to the green "kind": 1 = flora only, 2 = fauna only, 0 = both. "species"/
; "creatures"/"all" (or both flora+fauna) => both. This is what keeps "fauna" from greening flora too.
int Function _SpeciesKind(string asCategories) global
    bool doFlora = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "flora") || CompletePlanetSurveyNative.CategoryEnabled(asCategories, "species") || CompletePlanetSurveyNative.CategoryEnabled(asCategories, "creatures")
    bool doFauna = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "fauna") || CompletePlanetSurveyNative.CategoryEnabled(asCategories, "species") || CompletePlanetSurveyNative.CategoryEnabled(asCategories, "creatures")
    If doFlora && !doFauna
        Return 1
    ElseIf doFauna && !doFlora
        Return 2
    EndIf
    Return 0
EndFunction

; Player-facing result: always log. Debug DLL → modal MessageBox (author). Ship/releasedbg → short
; toast only (no "DEBUG"-titled modal). Errors/guards use Debug.Notification directly and always show.
Function _ShowResult(string asMsg) global
    CompletePlanetSurveyNative.DebugLog("Result: " + asMsg)
    If CompletePlanetSurveyNative.IsDebugBuild()
        Debug.MessageBox(asMsg)
    Else
        Debug.Notification(asMsg)
    EndIf
EndFunction

; CURRENT planet — pick categories (comma list of resources/traits/fauna/flora, or "all"):
;   cgf "CompletePlanetSurveyQuest.CompletePlanet" "resources,traits,fauna,flora"
;   cgf "CompletePlanetSurveyQuest.CompletePlanet" "resources,traits"
Function CompletePlanet(string asCategories) global
    ; Invalid category (typo like "res"/"creature", or empty) -> clean no-op, not a half-run.
    If !CompletePlanetSurveyNative.CategoriesValid(asCategories)
        Debug.Notification("Unknown category. Use: resources, traits, fauna, flora, or all.")
        Return
    EndIf
    ; Issue #13 re-entrancy gate: see the file-header note. Rejected cleanly (no cache touched) if a
    ; run — including an auto-complete dispatch — is already active. gen is this run's GENERATION
    ; token: EndRun only honours the release while this generation is still current (a stolen gate
    ; WARN-logs and does not release the thief's).
    int gen = CompletePlanetSurveyNative.TryBeginRun("CompletePlanet")
    If gen == 0
        Debug.Notification("A survey is already running. Wait for it to finish.")
        CompletePlanetSurveyNative.DebugLog("CompletePlanet: rejected — a completion run is already in progress")
        Return
    EndIf
    _CompletePlanetCore(asCategories, gen)
    CompletePlanetSurveyNative.EndRun(gen, "CompletePlanet")
EndFunction

; The actual on-surface completion body (issue #13: extracted so _AutoCompleteCurrentPlanet — the
; hand-scanner auto-complete dispatch target — can run it under ITS OWN gate acquisition, without a
; nested TryBeginRun that would immediately reject itself; the gate is one process-wide flag, not
; per-caller-reentrant). aiGeneration is the caller's gate token — the IsRunActive check below makes
; this Core FAIL-CLOSED: it is a global function (console-reachable via cgf), and without the check
; a direct invocation would bypass the wrappers' gate entirely.
Function _CompletePlanetCore(string asCategories, int aiGeneration, bool abAuto = false) global
    If !CompletePlanetSurveyNative.IsRunActive(aiGeneration)
        CompletePlanetSurveyNative.DebugLog("_CompletePlanetCore: refused — caller does not hold the current run gate (direct cgf invocation, or the gate was stolen); use CompletePlanet instead")
        Return
    EndIf
    ; A manual command wins over a queued auto-complete-on-scan: cancel any pending
    ; _AutoCompleteCurrentPlanet -> CompletePlanet("all") so an explicit category isn't overridden.
    CompletePlanetSurveyNative.CancelPendingAutoComplete()
    ; Load the plugin-file galaxy data now if this is the session's first command. This native may run
    ; on a script worker thread; the completion natives below run on the game's main thread (review M5),
    ; where the one-off file read would be a visible hitch.
    CompletePlanetSurveyNative.IsGalaxyDataUsable()

    ; abAuto = the Hand Scanner auto-complete dispatch, not a typed command. A scan made inside a
    ; building or cave is an ordinary thing to do, so the auto path stays silent here (log only)
    ; instead of telling the player to leave a ship they are not in (review L3).
    Actor playerRef = Game.GetPlayer()
    If playerRef.IsInInterior()
        If abAuto
            CompletePlanetSurveyNative.DebugLog("AutoComplete (Hand Scanner): player is in an interior cell — skipped silently (scan again outdoors)")
        Else
            Debug.Notification("Go outside first. This command needs you on the planet's surface, not in an interior.")
        EndIf
        Return
    EndIf
    Planet currentPlanet = playerRef.GetCurrentPlanet()
    If currentPlanet == None
        If abAuto
            CompletePlanetSurveyNative.DebugLog("AutoComplete (Hand Scanner): no current planet — skipped silently")
        Else
            Debug.Notification("Stand on a planet first.")
        EndIf
        Return
    EndIf

    ; abDiscover=false: we're standing on this world, so its knowledge entry already exists and the
    ; async re-discover (ID_102650) would evict freshly written species markers (green -> blue).
    float surveyAfter = _CompletePlanetForm(currentPlanet, asCategories, false)
    Debug.Notification("Planet survey: " + (surveyAfter * 100) as int + "%")
    ; Survey mission on this planet: the game's own handler finishes it (the ship is here). This is
    ; the belt to that braces — and it finishes a mission whose target was completed from afar earlier.
    _FinishSurveyMissions("CompletePlanet")
EndFunction

; Complete ONE planet (by Planet object) for the given categories — the shared core of BOTH the
; on-surface CompletePlanet (current planet) and the galaxy-map scan hook (the scanned body). All
; ref-free (no spawn, no teleport), so it works on a remote/never-visited world by form id.
; abDiscover: ensure the planet's knowledge entry exists first (ref-free engine discover) — REQUIRED
; for a never-visited / remotely-scanned body so the resource + species writes land; pass FALSE for
; the planet you're standing on (its entry exists, and the async re-discover can evict fresh markers).
; Returns the planet's survey percent (0..1) after completion.
float Function _CompletePlanetForm(Planet akPlanet, string asCategories, bool abDiscover) global
    bool doResources = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "resources")
    bool doTraits    = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "traits")
    bool doSpecies   = _WantsSpecies(asCategories)
    Form planetForm  = akPlanet as Form
    int[] statsBefore = _StatsSnapshot()   ; Statistics evidence for the log (see _LogStatsDelta)

    ; Resources + species need the knowledge entry to exist (ResolvePlanetSubobj is a pure lookup) —
    ; discover it ref-free first so those writes land on a never-visited world. Traits are self-sufficient.
    If abDiscover && (doResources || doSpecies)
        CompletePlanetSurveyNative.DiscoverPlanetEntry(planetForm)
    EndIf

    ; Resources before species (so a following green wins — matches the proven completion order).
    int resourceCount = 0
    int traitCount    = 0
    int speciesCount  = 0
    If doResources
        resourceCount = CompletePlanetSurveyNative.MarkResourcesForPlanet(planetForm, 100)
    EndIf
    If doTraits
        ; Trait discovery, ref-free, done the way the game's own DiscoverPlanetTrait does it (known +
        ; trait XP + the SQ_PlanetTraitDiscovered event — see MarkTraits). The in-world "0/N SCANNED"
        ; pillars resolve on arrival/re-entry via the game's own CheckForScanTargetUpdate (the trait is known).
        traitCount = MarkTraits(akPlanet, akPlanet.GetKeywordTypeList(44))
    EndIf
    If doSpecies
        ; Ref-free green: +0x21 scan flag + the +0x08 ESM-derived marker catalogue. No spawning, no
        ; scanner churn. _SpeciesKind keeps "fauna" = creatures only and "flora" = plants only.
        int speciesKind = _SpeciesKind(asCategories)
        speciesCount = _GreenPlanet(planetForm, speciesKind)
        ; M4: creatures were completed on the planet we're standing on -> let a running "scan a
        ; creature" radiant quest re-check its target (it never hears the mod's completions).
        If speciesKind != 1 && akPlanet == Game.GetPlayer().GetCurrentPlanet()
            _NudgeScanCreatureQuests()
        EndIf
    EndIf
    float surveyAfter = akPlanet.GetSurveyPercent()
    CompletePlanetSurveyNative.DebugLog("_CompletePlanetForm[" + asCategories + "]: traits=" + traitCount + " resources=" + resourceCount + " species=" + speciesCount + " survey=" + (surveyAfter * 100) as int + "%")
    _ReconcilePlanetsScanned()   ; surveying this world implies it was scanned -> keep Planets Scanned >= Fully Surveyed
    _LogStatsDelta(akPlanet + " " + asCategories, statsBefore)
    Return surveyAfter
EndFunction

; CURRENT star system — every planet/moon orbiting the same star as the world you're on (or over),
; same category strings as everything else. All ref-free (no spawn, no teleport): works on foot or
; from orbit anywhere in the system; the system is resolved from your current planet, so deep space
; (no current planet) refuses honestly. Bodies come from the plugin files' authored galaxy data
; (multi-master, so DLC systems like Va'ruun'kai work), and each body runs the SAME per-planet core
; as CompletePlanet — discover-if-remote, then resources / traits / species-green per category.
;   cgf "CompletePlanetSurveyQuest.CompleteSystem" "all"
;   cgf "CompletePlanetSurveyQuest.CompleteSystem" "resources,traits"
Function CompleteSystem(string asCategories) global
    If !CompletePlanetSurveyNative.CategoriesValid(asCategories)   ; typo/empty -> clean no-op
        Debug.Notification("Unknown category. Use: resources, traits, fauna, flora, or all.")
        Return
    EndIf
    ; Issue #13 re-entrancy gate — same wrapper/Core pattern as every other public command (see the
    ; file-header note + TryBeginRun's doc comment for the stuck-gate failsafe and generation token).
    int gen = CompletePlanetSurveyNative.TryBeginRun("CompleteSystem")
    If gen == 0
        Debug.Notification("A survey is already running. Wait for it to finish.")
        CompletePlanetSurveyNative.DebugLog("CompleteSystem: rejected — a completion run is already in progress")
        Return
    EndIf
    _CompleteSystemCore(asCategories, gen)
    CompletePlanetSurveyNative.EndRun(gen, "CompleteSystem")
EndFunction

; The actual system body. aiGeneration is the caller's gate token — the IsRunActive check makes this
; Core FAIL-CLOSED like the other _Complete*Core functions: it is a global function (console-reachable
; via cgf) and would otherwise bypass the wrapper's gate entirely.
Function _CompleteSystemCore(string asCategories, int aiGeneration) global
    If !CompletePlanetSurveyNative.IsRunActive(aiGeneration)
        CompletePlanetSurveyNative.DebugLog("_CompleteSystemCore: refused — caller does not hold the current run gate (direct cgf invocation, or the gate was stolen); use CompleteSystem instead")
        Return
    EndIf
    CompletePlanetSurveyNative.CancelPendingAutoComplete()   ; manual command wins over queued auto-complete
    CompletePlanetSurveyNative.IsGalaxyDataUsable()          ; first-use file read off the main thread (see _CompletePlanetCore)

    ; Anchor: the planet you're standing on or orbiting names the system. In deep space there is no
    ; current planet and therefore no system to resolve — refuse honestly instead of guessing.
    Planet currentPlanet = Game.GetPlayer().GetCurrentPlanet()
    If currentPlanet == None
        Debug.Notification("Travel to a planet or moon in this system first.")
        Return
    EndIf
    ; Survey mission at the ship's planet: finish it first (see _ShipMissionBlocksRun). The ship's
    ; planet is always in this system, so it is always in scope.
    If _ShipMissionBlocksRun(asCategories, "CompleteSystem", 0, aiGeneration)
        Return
    EndIf
    ; ENUMERATE-FIRST invariant (issue #13): build this run's own work list before consuming any
    ; index — never walk a list a previous run built. 0 = the anchor is unknown to the ESM galaxy
    ; map (or the parse degraded) — refuse, don't half-run.
    int n = CompletePlanetSurveyNative.EnumerateSystemPlanets(currentPlanet as Form)
    If n <= 0
        Debug.Notification("Could not find this system's planets. Check the SFSE log.")
        Return
    EndIf

    float t0 = Utility.GetCurrentRealTime()
    bool doResources = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "resources")
    bool doTraits    = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "traits")
    bool doSpecies   = _WantsSpecies(asCategories)
    ; Belt-and-braces (mirrors _CompleteLifePlanetsCore): CategoriesValid in the wrapper already
    ; guarantees at least one recognized token, but the guard keeps a future direct caller honest.
    If !doResources && !doTraits && !doSpecies
        Debug.Notification("No categories selected.")
        Return
    EndIf

    ; MAIN PASS: per body, capture the pre-write 100% state (for the post-run "newly completed"
    ; metric below), then run the shared per-planet core — discover-if-needed + the requested
    ; categories, ref-free. abDiscover=false for the planet you're physically on: its entry exists,
    ; and the async re-discover would evict freshly written species markers (exactly as
    ; CompletePlanet / CompleteLifePlanets handle it).
    int preComplete = 0
    int resolveMisses = 0
    int i = 0
    While i < n
        int pid = CompletePlanetSurveyNative.GetSystemPlanetFormIdAt(i)
        Planet p = Game.GetForm(pid) as Planet
        If p == None
            ; A non-zero id that doesn't resolve to a Planet is exactly the failure DLC-system
            ; debugging needs named, not swallowed (PR #26 review) — e.g. a Creation was removed,
            ; or the runtime remap went stale.
            If pid != 0
                resolveMisses += 1
                CompletePlanetSurveyNative.DebugLog("_CompleteSystemCore: system-list formId " + pid + " did not resolve to a Planet — body skipped (plugin removed, or a stale runtime remap?)")
            EndIf
        Else
            If p.GetSurveyPercent() >= 1.0
                preComplete += 1
            EndIf
            _CompletePlanetForm(p, asCategories, p != currentPlanet)
        EndIf
        i += 1
    EndWhile

    ; FINALIZE PASS — same reason as CompleteLifePlanets: DiscoverPlanetEntry creates a never-visited
    ; world's knowledge entry ASYNCHRONOUSLY, so a same-pass resource/species write can land before
    ; the entry exists and no-op, leaving that body just under 100%. Yield a beat, then re-run the
    ; categories for any body still short. Deliberately no re-discover (the entry now exists, and
    ; re-discovering would re-count Planets Scanned). Only needed when we created entries; a
    ; traits-only run is self-sufficient and completes in the first loop.
    If doResources || doSpecies
        Utility.Wait(1.0)
        ; Issue #13 (PR #26 review): re-validate the gate on wake BEFORE consuming the system list
        ; again — mirrors the barren core's post-popup recheck. If the gate was stolen (stuck-run
        ; timeout) or session-cleared during the Wait, the new owner may already be refilling the
        ; enumeration caches; abort without touching them.
        If !CompletePlanetSurveyNative.IsRunActive(aiGeneration)
            CompletePlanetSurveyNative.DebugLog("_CompleteSystemCore: gate lost while waiting for the deferred entry creates (stolen after the stuck-run timeout, or session-cleared) — aborting without touching the caches")
            Return
        EndIf
        i = 0
        While i < n
            int fpid = CompletePlanetSurveyNative.GetSystemPlanetFormIdAt(i)
            Planet fp = Game.GetForm(fpid) as Planet
            If fp != None && fp.GetSurveyPercent() < 1.0
                _CompletePlanetForm(fp, asCategories, false)
            EndIf
            i += 1
        EndWhile
    EndIf

    ; RESULT METRIC (PR #26 review): "newly completed" is measured AFTER processing + finalize —
    ; postComplete - preComplete — never charged up front on the old !wasComplete counter, which
    ; claimed success before it was known (partial categories, failed writes and unresolvable forms
    ; all inflated it). Partial category mixes that can't reach 100% now honestly report 0 newly
    ; completed (the popup's "processed" wording covers the work that still happened).
    int postComplete = 0
    i = 0
    While i < n
        int qpid = CompletePlanetSurveyNative.GetSystemPlanetFormIdAt(i)
        Planet qp = Game.GetForm(qpid) as Planet
        If qp != None && qp.GetSurveyPercent() >= 1.0
            postComplete += 1
        EndIf
        i += 1
    EndWhile
    int worlds = postComplete - preComplete
    If worlds < 0
        worlds = 0
    EndIf

    float secs = Utility.GetCurrentRealTime() - t0
    CompletePlanetSurveyNative.DebugLog("CompleteSystem[" + asCategories + "]: " + n + " system bodies processed, at-100% " + preComplete + " -> " + postComplete + " (" + worlds + " newly completed), " + resolveMisses + " unresolved, in " + secs + "s")
    int missionsFinished = _FinishSurveyMissions("CompleteSystem")   ; a mission whose target this run completed from afar
    If missionsFinished > 0
        CompletePlanetSurveyNative.DebugLog("CompleteSystem: " + missionsFinished + " survey mission(s) finished")
    EndIf
    If worlds > 0
        _ShowResult("Done. " + worlds + " of " + n + " worlds newly fully surveyed.")
    Else
        _ShowResult("Done. No new full surveys — already complete, or only some categories were requested.")
    EndIf
EndFunction

; Complete the survey for every UNINHABITED planet/moon in the galaxy (no flora/fauna) in one pass —
; ref-free (no teleport, no spawn). Worlds WITH species are deliberately skipped (their flora/fauna
; can't be greened by this command — that's the separate CompleteLifePlanets command). Console:
;   cgf "CompletePlanetSurveyQuest.CompleteBarrenPlanets" "resources,traits"
; Barren = worlds with no flora/fauna. Resources are written by the sweep as it discovers each
; world (always applied); "traits" additionally marks each world's traits known.
; abShowResult=false suppresses the result popup (CompleteAllPlanets shows ONE combined result instead);
; the immersive CPSRecallMessage intro always shows. Returns the count of barren worlds NEWLY completed
; THIS RUN (resources path: the sweep's own attempted set now at 100%; traits-only: worlds the trait
; pass carried from <100% to 100%) — 0 on a re-run of an already-complete galaxy.
int Function CompleteBarrenPlanets(string asCategories, bool abShowResult = true) global
    If !CompletePlanetSurveyNative.CategoriesValid(asCategories)   ; typo/empty -> clean no-op
        Debug.Notification("Unknown category. Use: resources, traits, fauna, flora, or all.")
        Return 0
    EndIf
    ; Issue #13 re-entrancy gate: acquired BEFORE any work (including the intro popup below) so a
    ; second invocation can't even start the chunked Phase 1 loop while ours is mid-sweep. Acquiring
    ; before the MODAL popup means an AFK player can hold the gate past the stuck-run timeout — that
    ; is safe by design: a steal supersedes this run's generation, so our late EndRun WARN-logs and
    ; is ignored (never releases the thief's gate). See the file-header note + TryBeginRun's doc
    ; comment (CompletePlanetSurveyNative.psc) for the full stuck-gate failsafe.
    int gen = CompletePlanetSurveyNative.TryBeginRun("CompleteBarrenPlanets")
    If gen == 0
        Debug.Notification("A survey is already running. Wait for it to finish.")
        CompletePlanetSurveyNative.DebugLog("CompleteBarrenPlanets: rejected — a completion run is already in progress")
        Return 0
    EndIf
    int result = _CompleteBarrenPlanetsCore(asCategories, abShowResult, gen)
    CompletePlanetSurveyNative.EndRun(gen, "CompleteBarrenPlanets")
    Return result
EndFunction

; The actual barren-galaxy sweep body (issue #13: extracted so CompleteAllPlanets can run it under
; ITS OWN single gate acquisition — see CompleteAllPlanets — without a nested TryBeginRun, which
; would immediately reject itself; the gate is one process-wide flag, not per-caller-reentrant).
; aiGeneration is the caller's gate token — the IsRunActive check below makes this Core FAIL-CLOSED:
; it is a global function (console-reachable via cgf), and without the check a direct invocation
; would bypass the wrappers' gate entirely.
int Function _CompleteBarrenPlanetsCore(string asCategories, bool abShowResult, int aiGeneration) global
    If !CompletePlanetSurveyNative.IsRunActive(aiGeneration)
        CompletePlanetSurveyNative.DebugLog("_CompleteBarrenPlanetsCore: refused — caller does not hold the current run gate (direct cgf invocation, or the gate was stolen); use CompleteBarrenPlanets instead")
        Return 0
    EndIf
    CompletePlanetSurveyNative.CancelPendingAutoComplete()   ; manual command wins over queued auto-complete
    bool doTraits    = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "traits")
    bool doResources = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "resources")
    ; Barren worlds have ONLY resources + traits (no flora/fauna). A pure species run
    ; ("fauna"/"flora"/"species"/"creatures", no resources/traits) has nothing to complete here —
    ; return early so the category is RESPECTED: CompleteAllPlanets "fauna" must green fauna on the
    ; LIFE worlds only and NOT run the barren resource/survey sweep (the "completing entire planets" bug).
    If !doResources && !doTraits
        Return 0
    EndIf
    ; FAIL CLOSED (review M6): the barren list is "every planet NOT in the plugin-file species map".
    ; If that map did not load, every living world would be swept as barren and left half-complete in
    ; the save. Refuse visibly instead (the native logs the reason at ERROR).
    If !CompletePlanetSurveyNative.IsGalaxyDataUsable()
        CompletePlanetSurveyNative.DebugLogError("CompleteBarrenPlanets: refused — the game's plugin files could not be read, so barren worlds cannot be told from living ones. Nothing was changed.")
        Debug.Notification("Could not read the game's planet data. Nothing was changed. Check the SFSE log.")
        Return 0
    EndIf
    ; Survey mission at the ship's planet: finish it first when it is a barren world; a living one is
    ; outside this command, so the run stops there (see _ShipMissionBlocksRun).
    If _ShipMissionBlocksRun(asCategories, "CompleteBarrenPlanets", 1, aiGeneration, abShowResult)
        Return 0
    EndIf
    int[] statsBefore = _StatsSnapshot()   ; Statistics evidence for the log (see _LogStatsDelta)
    ; Nothing is kept out of the native barren list any more (survey-mission targets are completed and
    ; their missions finished at the end of the run); clear whatever an older run left there.
    CompletePlanetSurveyNative.ClearExcludedPlanets()
    ; Immersive framing as a MODAL popup — the CK-authored MESG record CPSRecallMessage (0x807),
    ; NOT a toast. A toast would be buried under the cascade of native "<Planet> Survey Data"
    ; notifications that drains over several minutes. Message.Show() is modal and blocks until the
    ; player presses OK, so the narrative lands first; the cascade that follows becomes the story.
    ; FAIL-OPEN (see the PINNED ESM FORMIDS policy block above): a missing OR wrong-type form only
    ; skips the popup (both logged, not silent) — the sweep below runs regardless.
    Form recallForm = ResolveEsmForm(_FormId_RecallMessage(), "MESG CPSRecallMessage (intro popup, 0x807)")
    Message recallMsg = recallForm as Message
    If recallForm != None && recallMsg == None
        ; Resolved but wrong type = renumbered FormID pointing at another record (issue #12 review).
        CompletePlanetSurveyNative.DebugLogError("CompleteBarrenPlanets: 'MESG CPSRecallMessage (intro popup, 0x807)' resolved but is NOT a Message — FormID renumbered to a different record type? (verify in xEdit; see docs/ESM-BINARY-EDIT-CHECKLIST.md)")
    EndIf
    If recallMsg != None
        recallMsg.Show()
    EndIf

    ; Issue #13: the modal Show() above is the one place this run can legitimately outlive the
    ; stuck-run timeout (a player AFK on the popup) and have its gate STOLEN while still alive.
    ; Re-validate the generation on wake: if the gate was stolen (or session-cleared) while we sat
    ; on the popup, abort BEFORE enumerating/consuming any cache — the thief owns the caches now.
    If !CompletePlanetSurveyNative.IsRunActive(aiGeneration)
        CompletePlanetSurveyNative.DebugLog("_CompleteBarrenPlanetsCore: gate lost while waiting on the intro popup (stolen after the stuck-run timeout, or session-cleared) — aborting without touching the caches")
        Return 0
    EndIf

    ; Phase timings via Utility.GetCurrentRealTime (real seconds) so the log shows how long each
    ; phase actually takes. tStart is captured AFTER the popup closes, so it excludes the player's
    ; reading time and measures pure compute. Phase 1 also logs precise ms on the C++ side.
    float tStart = Utility.GetCurrentRealTime()

    ; Issue #13: the re-entrancy gate is held here — acquired by the CompleteBarrenPlanets wrapper
    ; (or CompleteAllPlanets) BEFORE this Core function was even called, and just re-validated above
    ; — so the chunked Phase 1 loop below, which widens the mid-run window across frames
    ; (Utility.Wait between chunks), cannot be interleaved by a second invocation.

    ; 1) Phase 1 chunked across frames (issue #9) — RESOURCES path only (issue #16). ENUMERATE all
    ;    barren PNDT formIds (cheap), then process them in chunks of kBarrenChunkSize with a short
    ;    Wait between so the ~1798-planet work does not hitch a single frame. Per-planet semantics
    ;    (guard → discover → write → post-check → conditional event → straggler/fault) are unchanged;
    ;    the consecutive-fault streak spans chunks; on abort (-1) remaining worlds are notAttempted
    ;    and we break. Chunk size 150: ballpark 100–200 keeps a chunk under a frame if per-planet
    ;    work is ~0.5–1 ms (discover + write + two IsPlanetFullyMarked checks), while limiting Wait
    ;    hops to ~12 for a full barren galaxy.
    ;    A TRAITS-ONLY run skips the sweep machinery entirely — it used to drive these same chunks
    ;    with abWriteResources=false purely to populate the swept list for the trait pass below;
    ;    that pass now enumerates barren worlds directly (EnumerateBarrenPlanets), so nothing here
    ;    is needed and none of the sweep/straggler/notAttempted state gets touched or consumed.
    int n = 0
    If doResources
        int kBarrenChunkSize = 150
        int workCount = CompletePlanetSurveyNative.CompleteAllPlanetsSurveyData(true)
        int startIdx = 0
        While startIdx < workCount
            int advanced = CompletePlanetSurveyNative.SweepBarrenChunk(startIdx, kBarrenChunkSize, true)
            If advanced < 0
                ; Consecutive-fault cap aborted the sweep — remaining notAttempted already recorded.
                startIdx = workCount
            ElseIf advanced == 0
                startIdx = workCount
            Else
                startIdx += advanced
                ; Yield so the engine can run a frame (slate cascade / UI / async entry creates).
                If startIdx < workCount
                    Utility.Wait(0.1)
                EndIf
            EndIf
        EndWhile
        n = CompletePlanetSurveyNative.GetSweepCompletedCount()
    EndIf
    float tAfterSweep = Utility.GetCurrentRealTime()

    ; 2) STRAGGLER-ONLY finalize with bounded retry (issue #6). Phase 1 already writes each planet's
    ;    state and — once fully written — fires its completion event in the same frame (write-before-
    ;    event, issue #8), AND records exactly which planets it could NOT fully write (the async
    ;    ID_102650 knowledge-entry create hadn't flushed, so the write no-op'd). Only THOSE need the
    ;    mop-up — planets completed in-frame need no finalize call at all, so the historical restamp
    ;    of the whole sweep is gone (the perf win). Bounded: at most 3 passes with Utility.Wait(1.0)
    ;    before each (entry creates flush within moments — far faster than the minutes-long award-
    ;    queue drain — so 1s per pass is generous), NEVER unbounded. FinalizeSweptPlanet removes a
    ;    resolved planet from the native list, so later passes only re-try what is still pending
    ;    (iterate BACKWARDS: removal keeps the remaining indices valid). Resources-path only — the
    ;    finalize writes resources, so a traits-only run must never invoke it (its stragglers, if
    ;    any, are fault-path records with nothing to finalize). After the final pass,
    ;    ReportSweepFailures(true) logs every never-resolved planet at ERROR (formId + name +
    ;    failure mode) and returns the count for the result popup below.
    int failedCount = 0
    If doResources
        int pass = 0
        int remaining = CompletePlanetSurveyNative.GetStragglerCount()
        While pass < 3 && remaining > 0
            Utility.Wait(1.0)   ; let the deferred entry creates flush before (re)trying
            int beforePass = remaining
            int si = CompletePlanetSurveyNative.GetStragglerCount() - 1
            While si >= 0
                int sfid = CompletePlanetSurveyNative.GetStragglerFormIdAt(si)
                If sfid != 0
                    CompletePlanetSurveyNative.FinalizeSweptPlanet(sfid)   ; 1 = complete (self-removes), 0 = still not ready
                EndIf
                si -= 1
            EndWhile
            remaining = CompletePlanetSurveyNative.GetStragglerCount()
            pass += 1
            CompletePlanetSurveyNative.DebugLog("Finalize pass " + pass + "/3: stragglers " + beforePass + " -> " + remaining)
        EndWhile
        failedCount = CompletePlanetSurveyNative.ReportSweepFailures(true)
    EndIf
    ; Sweep-abort surfacing: worlds the C++ sweep never even ATTEMPTED (its consecutive-fault cap
    ; tripped and aborted the sweep). Separate from failedCount — those planets are in neither the
    ; straggler list nor the failure report — so the popup below never under-reports an aborted sweep.
    ; Resources-gated (issue #16): only the resources path runs the sweep now, so a traits-only run
    ; must not read this counter — it would report a PREVIOUS run's stale residue.
    int notAttempted = 0
    If doResources
        notAttempted = CompletePlanetSurveyNative.GetSweepNotAttemptedCount()
    EndIf

    ; 3) Trait pass across ALL barren worlds. Decoupled from the sweep (issue #16): enumerated
    ;    directly via EnumerateBarrenPlanets — the exact classification the sweep uses — instead of
    ;    reading the swept list, so a traits-only run never depends on the resources sweep populating
    ;    state (and an aborted sweep no longer hides not-attempted worlds from the trait pass;
    ;    MarkTraits is self-sufficient). The slate is a 100%-side-effect of the resource writes, so a
    ;    traits-only run on a resource-incomplete world correctly drops none.
    ;    WORK vs METRICS (PR #26 review): this galaxy-absolute list is for the trait WORK only. The
    ;    completion metric must stay a THIS-RUN count — tallying "at 100%" over ALL barren made every
    ;    re-run report the whole galaxy as freshly completed and broke CompleteAllPlanets' "already
    ;    fully surveyed" branch (its barren+life==0 test could never fire again). So: a traits-only
    ;    run counts the worlds THIS trait pass carried from <100% to 100% (an honest 0 when nothing
    ;    transitioned); the resources path's tally comes from the sweep's own set just below.
    int barrenEnumerated = 0
    int traitsMarked = 0
    int fullyComplete = 0
    int i = 0
    If doTraits
        barrenEnumerated = CompletePlanetSurveyNative.EnumerateBarrenPlanets()
        While i < barrenEnumerated
            int fid = CompletePlanetSurveyNative.GetBarrenPlanetFormIdAt(i)
            Planet p = Game.GetForm(fid) as Planet
            If p != None
                bool wasDone = false
                If !doResources
                    wasDone = p.GetSurveyPercent() >= 1.0   ; pre-state for the traits-only transition metric
                EndIf
                traitsMarked += MarkTraits(p, p.GetKeywordTypeList(44), false)   ; quiet: one summary line below
                If !doResources && !wasDone && p.GetSurveyPercent() >= 1.0
                    fullyComplete += 1   ; traits-only: newly carried to 100% by THIS pass
                EndIf
            EndIf
            i += 1
        EndWhile
    EndIf

    ; Completion tally for the RESOURCES path — the sweep's THIS-RUN set only (GetSweepPlanetFormIdAt:
    ; exactly the planets the sweep attempted this run; worlds already complete at run start were
    ; skipped by the pre-write guard and never enter it). This restores the honest re-run semantics
    ; the result popup and CompleteAllPlanets' combined popup are worded around (PR #26 review — the
    ; galaxy-absolute tally regression).
    If doResources
        int sweptCount = CompletePlanetSurveyNative.GetSweepPlanetCount()
        i = 0
        While i < sweptCount
            int swfid = CompletePlanetSurveyNative.GetSweepPlanetFormIdAt(i)
            Planet swp = Game.GetForm(swfid) as Planet
            If swp != None && swp.GetSurveyPercent() >= 1.0
                fullyComplete += 1
            EndIf
            i += 1
        EndWhile
    EndIf
    float tAfterFinalize = Utility.GetCurrentRealTime()

    ; Diagnostics keep the this-run vs galaxy-absolute numbers SEPARATE (PR #26 review) so
    ; abort/straggler triage stays possible: sweepCompleted = this-run sweep successes (0 when no
    ; resources sweep ran), barrenEnumerated = the galaxy-absolute barren list the trait pass walked
    ; (0 when no trait pass ran), newlyAt100 = this run's completion metric (see WORK vs METRICS above).
    CompletePlanetSurveyNative.DebugLog("Sweep result: sweepCompleted=" + n + " barrenEnumerated=" + barrenEnumerated + " newlyAt100=" + fullyComplete + " traitsMarked=" + traitsMarked + " (each: game SetTraitKnown + trait XP + SQ_PlanetTraitDiscovered event) stragglersUnresolved=" + failedCount + " notAttempted=" + notAttempted)
    _LogStatsDelta("CompleteBarrenPlanets " + asCategories, statsBefore)
    int missionsFinished = _FinishSurveyMissions("CompleteBarrenPlanets")   ; a mission whose target this run completed from afar
    If missionsFinished > 0
        CompletePlanetSurveyNative.DebugLog("CompleteBarrenPlanets: " + missionsFinished + " survey mission(s) finished")
    EndIf

    ; NO galaxy-wide green pass here. Greening a world's flora/fauna requires the per-(planet,species)
    ; CANONICAL id the engine only produces when the biome materializes the creature on-planet — it
    ; cannot be written ref-free without leaving the outline blue (an invalid state). So living
    ; worlds are completed by CompleteLifePlanets; this command completes the barren bodies and
    ; catalogues survey data + traits galaxy-wide.
    float tEnd = Utility.GetCurrentRealTime()

    ; Explicit per-phase durations (seconds) — so "how long did it take" is in the log directly.
    float secSweep    = tAfterSweep - tStart
    float secFinalize = tAfterFinalize - tAfterSweep
    float secTotal    = tEnd - tStart
    CompletePlanetSurveyNative.DebugLog("Timing(s): phase1(sweep)=" + secSweep + " phase2(finalize)=" + secFinalize + " total=" + secTotal)

    ; Result UI via _ShowResult: debug DLL → modal; ship/releasedbg → short toast + always log.
    ; Suppressed when CompleteAllPlanets runs us (it shows ONE combined result for the whole galaxy).
    _ReconcilePlanetsScanned()   ; keep Planets Scanned >= Planets Fully Surveyed after the barren sweep
    If abShowResult
        ; fullyComplete is the THIS-RUN count (newly completed — 0 on a re-run of an already-done
        ; galaxy), so the wording says "newly": the popup never re-claims prior runs' work.
        string resultMsg = "Done. " + fullyComplete + " barren worlds newly fully surveyed. Worlds with life need Complete Life Planets (or land on them)."
        If failedCount > 0
            ; Straggler-failure surfacing (issue #6): count is visible to the player; SFSE log names each.
            resultMsg += " Warning: " + failedCount + " worlds failed — run again or check the SFSE log."
        EndIf
        If notAttempted > 0
            resultMsg += " Warning: stopped early; " + notAttempted + " worlds not tried — run again."
        EndIf
        _ShowResult(resultMsg)
    EndIf
    Return fullyComplete
EndFunction

; Every world with LIFE (flora/fauna) — pick categories. ALL ref-free (no spawning, works from
; ANYWHERE — orbit, another system, on foot). Per world: discover the knowledge entry (so the
; ref-free writes land on never-visited worlds), then mark the requested categories. "resources"
; is pure (no species); "fauna,flora" greens via the +0x21 scan-flag + the ESM-derived +0x08
; marker catalogue. "traits" marks the trait known (DATA); the in-world "0/N" objects then finish
; on arrival (the game's own CheckForScanTargetUpdate, since the trait is now known) or on-foot via
; CompletePlanet "traits". Note: completing anything on a never-visited world discovers it (drops
; its Survey Data slate).
;   cgf "CompletePlanetSurveyQuest.CompleteLifePlanets" "resources,traits,fauna,flora"
;   cgf "CompletePlanetSurveyQuest.CompleteLifePlanets" "traits"
; abShowResult=false suppresses the result popup (CompleteAllPlanets shows ONE combined result instead).
; Returns the count of life-bearing worlds processed.
int Function CompleteLifePlanets(string asCategories, bool abShowResult = true) global
    If !CompletePlanetSurveyNative.CategoriesValid(asCategories)   ; typo/empty -> clean no-op
        Debug.Notification("Unknown category. Use: resources, traits, fauna, flora, or all.")
        Return 0
    EndIf
    ; Issue #13 re-entrancy gate: see the file-header note + TryBeginRun's doc comment
    ; (CompletePlanetSurveyNative.psc) for the stuck-gate failsafe and the generation token.
    int gen = CompletePlanetSurveyNative.TryBeginRun("CompleteLifePlanets")
    If gen == 0
        Debug.Notification("A survey is already running. Wait for it to finish.")
        CompletePlanetSurveyNative.DebugLog("CompleteLifePlanets: rejected — a completion run is already in progress")
        Return 0
    EndIf
    int result = _CompleteLifePlanetsCore(asCategories, abShowResult, gen)
    CompletePlanetSurveyNative.EndRun(gen, "CompleteLifePlanets")
    Return result
EndFunction

; The actual life-galaxy body (issue #13: extracted so CompleteAllPlanets can run it under ITS OWN
; single gate acquisition — see CompleteAllPlanets — without a nested TryBeginRun, which would
; immediately reject itself; the gate is one process-wide flag, not per-caller-reentrant).
; aiGeneration is the caller's gate token — the IsRunActive check below makes this Core FAIL-CLOSED:
; it is a global function (console-reachable via cgf), and without the check a direct invocation
; would bypass the wrappers' gate entirely.
int Function _CompleteLifePlanetsCore(string asCategories, bool abShowResult, int aiGeneration) global
    If !CompletePlanetSurveyNative.IsRunActive(aiGeneration)
        CompletePlanetSurveyNative.DebugLog("_CompleteLifePlanetsCore: refused — caller does not hold the current run gate (direct cgf invocation, or the gate was stolen); use CompleteLifePlanets instead")
        Return 0
    EndIf
    CompletePlanetSurveyNative.CancelPendingAutoComplete()   ; manual command wins over queued auto-complete
    bool doResources = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "resources")
    bool doTraits    = CompletePlanetSurveyNative.CategoryEnabled(asCategories, "traits")
    bool doSpecies   = _WantsSpecies(asCategories)
    If !doResources && !doTraits && !doSpecies
        Debug.Notification("No categories selected.")
        Return 0
    EndIf
    ; Fail closed like the barren sweep (review M6): the life-planet list IS the plugin-file data.
    If !CompletePlanetSurveyNative.IsGalaxyDataUsable()
        CompletePlanetSurveyNative.DebugLogError("CompleteLifePlanets: REFUSED — the plugin-file galaxy data is not usable, so there is no life-planet list. Nothing was changed.")
        If abShowResult
            Debug.Notification("Could not read the game's planet data. Nothing was changed. Check the SFSE log.")
        EndIf
        Return 0
    EndIf

    ; Survey mission at the ship's planet: finish it first when it is a living world; a barren one is
    ; outside this command, so the run stops there (see _ShipMissionBlocksRun).
    If _ShipMissionBlocksRun(asCategories, "CompleteLifePlanets", 2, aiGeneration, abShowResult)
        Return 0
    EndIf
    int traitsMarked = 0
    int[] statsBefore = _StatsSnapshot()   ; Statistics evidence for the log (see _LogStatsDelta)

    float t0 = Utility.GetCurrentRealTime()
    int worlds  = 0
    int greened = 0
    Planet curPlanet = Game.GetPlayer().GetCurrentPlanet()   ; skip the async re-discover for the LIVE planet (below)
    int n = CompletePlanetSurveyNative.EnumerateLifePlanets()
    int i = 0
    While i < n
        int pid = CompletePlanetSurveyNative.GetLifePlanetFormIdAt(i)
        Planet p = Game.GetForm(pid) as Planet
        If p != None
            Bool wasComplete = p.GetSurveyPercent() >= 1.0   ; already fully surveyed BEFORE this run?
            Form pf = p as Form
            ; Resources + species need the knowledge entry to exist (ResolvePlanetSubobj is a pure
            ; lookup) — discover it ref-free first so those writes land on never-visited worlds.
            ; (Trait-KNOWN via MarkTraits is self-sufficient.) EXCEPT the planet you're standing on: its
            ; entry already exists, and DiscoverPlanetEntry's ASYNC re-discover (ID_102650) reconciles the
            ; LIVE creatures back to the engine's view, evicting freshly written markers (e.g. Abilities)
            ; -> green flips to blue. Skip it for the current planet; the on-foot green handles it cleanly.
            If (doResources || doSpecies) && p != curPlanet
                CompletePlanetSurveyNative.DiscoverPlanetEntry(pf)
            EndIf
            If doResources
                CompletePlanetSurveyNative.MarkResourcesForPlanet(pf, 100)
            EndIf
            If doTraits
                ; Trait discovery (known + trait XP + SQ_PlanetTraitDiscovered — see MarkTraits). The
                ; in-world scan-target OBJECTS can't be completed remotely (they aren't loaded
                ; off-planet); they resolve on arrival via the game's own CheckForScanTargetUpdate.
                traitsMarked += MarkTraits(p, p.GetKeywordTypeList(44), false)   ; quiet: one summary line below
            EndIf
            If doSpecies
                ; Always (re)green — idempotent, keeps the outline green — but only COUNT worlds this run
                ; newly greened, so the result popup's "N greened" is honest on re-runs (matches worlds).
                Int gr = _GreenPlanet(pf, _SpeciesKind(asCategories))
                If gr > 0 && !wasComplete
                    greened += 1
                EndIf
            EndIf
            ; Count only worlds this run NEWLY brought forward (were < 100% before), so the result popup
            ; reflects actual work — re-running an already-complete galaxy reports 0, matching the barren
            ; sweep. (The writes above are idempotent no-ops on an already-surveyed world; only the count
            ; changes.) A category that can't reach 100% on its own (e.g. "fauna,flora", no resources) stays
            ; < 100%, so those worlds keep counting each run — expected, they never fully "complete".
            If !wasComplete
                worlds += 1
            EndIf
        EndIf
        i += 1
    EndWhile

    ; FINALIZE PASS. DiscoverPlanetEntry -> ID_102650 creates a never-visited world's knowledge entry
    ; ASYNCHRONOUSLY, so a handful of worlds' entries aren't ready when the same-pass resource/species
    ; writes ran above -> those worlds sit just under 100% after one loop. Utility.Wait yields frames so
    ; the deferred creates flush, then we re-run resources/traits/species for any world STILL < 100%.
    ; We deliberately do NOT re-run DiscoverPlanetEntry here: the entry now exists, and re-discovering
    ; would re-count Planets Scanned (each world is discovered/counted exactly once, in the loop above).
    ; This makes ONE command complete the whole set — the same reason the barren command has a finalize
    ; pass. Only needed when we created entries (doResources/doSpecies); a traits-only run is self-
    ; sufficient (MarkTraits needs no entry) and completes in the first loop.
    If doResources || doSpecies
        Utility.Wait(1.0)
        i = 0
        While i < n
            int fpid = CompletePlanetSurveyNative.GetLifePlanetFormIdAt(i)
            Planet fp = Game.GetForm(fpid) as Planet
            If fp != None && fp.GetSurveyPercent() < 1.0
                Form fpf = fp as Form
                If doResources
                    CompletePlanetSurveyNative.MarkResourcesForPlanet(fpf, 100)
                EndIf
                If doTraits
                    traitsMarked += MarkTraits(fp, fp.GetKeywordTypeList(44), false)
                EndIf
                If doSpecies
                    _GreenPlanet(fpf, _SpeciesKind(asCategories))
                EndIf
            EndIf
            i += 1
        EndWhile
    EndIf

    ; Every life world's traits are marked KNOWN (data) in the loop above; the in-world "0/N SCANNED"
    ; pillars resolve on arrival/re-entry via the game's own CheckForScanTargetUpdate (the trait is known).
    float secs = Utility.GetCurrentRealTime() - t0
    CompletePlanetSurveyNative.DebugLog("CompleteLifePlanets[" + asCategories + "]: " + worlds + " life worlds, " + greened + " greened, " + traitsMarked + " traits discovered (each: game SetTraitKnown + trait XP + SQ_PlanetTraitDiscovered event), in " + secs + "s")
    _LogStatsDelta("CompleteLifePlanets " + asCategories, statsBefore)
    int missionsFinished = _FinishSurveyMissions("CompleteLifePlanets")   ; a mission whose target this run completed from afar
    If missionsFinished > 0
        CompletePlanetSurveyNative.DebugLog("CompleteLifePlanets: " + missionsFinished + " survey mission(s) finished")
    EndIf
    _ReconcilePlanetsScanned()   ; keep Planets Scanned >= Planets Fully Surveyed after the life sweep + finalize
    If abShowResult
        _ShowResult("Done. " + worlds + " life worlds updated.")
    EndIf
    Return worlds
EndFunction

; Complete EVERY planet/moon in the galaxy — barren AND life-bearing — for the given categories, in
; ONE cohesive command. Shows the immersive CPSRecallMessage intro (the "main MSG") ONCE, runs both
; galaxy sweeps with their individual result popups SUPPRESSED, then shows ONE combined result. Together
; the two sweeps cover the whole galaxy (the barren sweep deliberately skips living worlds, so both are
; needed). DATA + ref-free species green are written galaxy-wide; the in-world trait OBJECTS still finish
; on-foot / auto-resolve on arrival (see CompleteLifePlanets).
;   cgf "CompletePlanetSurveyQuest.CompleteAllPlanets" "all"
;   cgf "CompletePlanetSurveyQuest.CompleteAllPlanets" "resources,traits"
Function CompleteAllPlanets(string asCategories) global
    If !CompletePlanetSurveyNative.CategoriesValid(asCategories)   ; typo/empty -> clean no-op (subs not run)
        Debug.Notification("Unknown category. Use: resources, traits, fauna, flora, or all.")
        Return
    EndIf
    ; Issue #13 re-entrancy gate: ONE acquisition covers BOTH sweeps below, which is why they are
    ; driven via the ungated _CompleteBarrenPlanetsCore/_CompleteLifePlanetsCore functions instead of
    ; the gated public CompleteBarrenPlanets/CompleteLifePlanets — calling those here would nest a
    ; second TryBeginRun under this one and immediately reject itself (the gate is one process-wide
    ; flag, not per-caller-reentrant). See the file-header note + TryBeginRun's doc comment
    ; (CompletePlanetSurveyNative.psc) for the stuck-gate failsafe.
    int gen = CompletePlanetSurveyNative.TryBeginRun("CompleteAllPlanets")
    If gen == 0
        Debug.Notification("A survey is already running. Wait for it to finish.")
        CompletePlanetSurveyNative.DebugLog("CompleteAllPlanets: rejected — a completion run is already in progress")
        Return
    EndIf
    ; M6: one visible refusal for the whole galaxy run when the plugin-file planet data is unusable
    ; (the sub-sweeps run with their own result UI suppressed and would read as "nothing new").
    If !CompletePlanetSurveyNative.IsGalaxyDataUsable()
        CompletePlanetSurveyNative.DebugLogError("CompleteAllPlanets: REFUSED — the plugin-file galaxy data is not usable (see the EsmReader lines above). Nothing was changed.")
        Debug.Notification("Could not read the game's planet data. Nothing was changed. Check the SFSE log.")
        CompletePlanetSurveyNative.EndRun(gen, "CompleteAllPlanets")
        Return
    EndIf
    ; Survey mission at the ship's planet: finish it ONCE here, before either sweep (the whole galaxy
    ; is in scope, so the planet always is). The sweeps' own checks then find nothing to do.
    If _ShipMissionBlocksRun(asCategories, "CompleteAllPlanets", 0, gen)
        CompletePlanetSurveyNative.EndRun(gen, "CompleteAllPlanets")
        Return
    EndIf
    ; CompleteBarrenPlanets shows the immersive CPSRecallMessage intro; both run with abShowResult=false
    ; so neither pops its own box — we present ONE cohesive combined result for the whole galaxy.
    ; Both Cores validate gen at entry (fail-closed) — if the barren Core's intro popup out-waits
    ; the stuck-run timeout and the gate is stolen, the life Core refuses too and the run winds down.
    int barren = _CompleteBarrenPlanetsCore(asCategories, false, gen)
    int life   = _CompleteLifePlanetsCore(asCategories, false, gen)
    ; Straggler-failure surfacing (issue #6): CompleteBarrenPlanets ran with its popup suppressed, so
    ; re-read the residual failure + not-attempted counts for the combined popup. abLogErrors=false —
    ; the barren sweep already logged each failed planet at ERROR; this only fetches the count (no
    ; duplicate lines). Gated on the category that actually ran the sweep — "resources" is now the
    ; ONLY path that drives the sweep machinery at all (issue #16: a traits-only run enumerates
    ; barren worlds directly and touches no sweep state), so any other run reading these lists would
    ; report a PREVIOUS run's stale residue.
    int failed = 0
    int notAttempted = 0
    If CompletePlanetSurveyNative.CategoryEnabled(asCategories, "resources")
        failed = CompletePlanetSurveyNative.ReportSweepFailures(false)
        notAttempted = CompletePlanetSurveyNative.GetSweepNotAttemptedCount()
    EndIf
    string failNote = ""
    If failed > 0
        failNote = " Warning: " + failed + " worlds failed — run again or check the SFSE log."
    EndIf
    If notAttempted > 0
        failNote += " Warning: stopped early; " + notAttempted + " worlds not tried — run again."
    EndIf
    ; barren/life are NEWLY-completed counts (0 when everything was already done): barren = the
    ; resources sweep's this-run completions, or — traits-only — the worlds the trait pass carried to
    ; 100%; life = worlds newly brought forward. So a re-run reads honestly as "already surveyed"
    ; instead of always re-claiming the whole galaxy (PR #26 review restored this). FAILURE-FIRST
    ; precedence: any failure/abort makes the headline "finished with problems" — never the
    ; contradictory "already fully surveyed ... WARNING: N worlds could not be finalized".
    If failed + notAttempted > 0
        _ShowResult("Finished with problems. Barren: " + barren + ", life: " + life + "." + failNote)
    ElseIf barren + life == 0
        _ShowResult("Already fully surveyed — nothing new." + failNote)
    Else
        _ShowResult("Galaxy survey complete. Barren: " + barren + ", life: " + life + "." + failNote)
    EndIf
    CompletePlanetSurveyNative.EndRun(gen, "CompleteAllPlanets")
EndFunction

; "Instant Scan" (GPOF 0x80E, default OFF, independent of the Hand/Orbital Scanner toggles): one hand
; scan completes a species. Dispatched by the C++ session poller after every game load and whenever the
; Pause/Settings menu closes, so a changed toggle applies as soon as you leave the menu. FAIL-CLOSED:
; an unresolved toggle reads as off -> the scan-count GMSTs are restored to their loaded (vanilla) values.
Function _SyncInstantScan() global
    bool enabled = False
    GameplayOption gpofOption = ResolveEsmToggle(_FormId_InstantScanToggle(), "GPOF CPSInstantScan (Instant Scan toggle, 0x80E)")
    If gpofOption != None
        enabled = gpofOption.GetValue() >= 0.5
    EndIf
    CompletePlanetSurveyNative.SetInstantScan(enabled)
EndFunction

; Called by the C++ scan hook on every species/resource scan. Reads the
; Settings > Gameplay toggle, short-circuits if disabled or planet already
; complete, then QUEUES CompleteSurvey. C++ poller dispatches it once the
; scanner UI has closed — avoids PlaceAtMe racing with live scanner state,
; which is what crashed the direct-dispatch path.
Function CompleteSurveyIfEnabled() global
    ; FAIL-CLOSED (see the PINNED ESM FORMIDS policy block near the top of this file): a missing
    ; toggle form is treated as "off" — logged by ResolveEsmForm, not silent.
    GameplayOption gpofOption = ResolveEsmToggle(_FormId_HandScannerToggle(), "GPOF CPSScanAutoComplete (Hand Scanner toggle, 0x80C)")
    If gpofOption == None
        ; Unresolved toggle (ESM disabled / renumbered): the error above is logged once per back-off
        ; window, not once per scan tick (review L3).
        CompletePlanetSurveyNative.NoteHandScannerToggleOff()
        Return
    EndIf
    If gpofOption.GetValue() < 0.5
        CompletePlanetSurveyNative.NoteHandScannerToggleOff()   ; hook stops dispatching per scan tick for a few seconds
        Return
    EndIf

    ; The toggle only MEANS something if the native hook that is SUPPOSED to invoke this function is
    ; actually armed (issue #12). NOTE: on a real sig-scan miss this guard normally never executes —
    ; a missing hook simply never dispatches here, so flipping the toggle produces NO Papyrus log
    ; line; the only signals are Hook::Install's load-time ERROR + one-time player notice. This is
    ; defense-in-depth for any future DIRECT invocation of this function without the hook armed.
    If !CompletePlanetSurveyNative.IsHandScannerHookInstalled()
        CompletePlanetSurveyNative.DebugLog("CompleteSurveyIfEnabled: Hand Scanner hook not installed this session (sig-scan miss at load — see the SFSE log) — ignoring")
        Return
    EndIf

    Planet currentPlanet = Game.GetPlayer().GetCurrentPlanet()
    If currentPlanet != None && currentPlanet.GetSurveyPercent() >= 1.0
        Return
    EndIf

    CompletePlanetSurveyNative.QueueCompleteSurvey()
EndFunction

; Orbital Scanner completion body (GPOF 0x80D). C++ only queues when GalaxyStarMapMenu is open and
; ScanLevelChanged fires (map Scan); drops the queue if the map closed / LoadingMenu opened before
; dispatch (land). Toggle fail-closed. Target FormID captured natively at queue time.
Function _GalaxyMapScanComplete() global
    ; FAIL-CLOSED (see the PINNED ESM FORMIDS policy block near the top of this file): a missing
    ; toggle form is treated as "off" — logged by ResolveEsmForm, not silent.
    GameplayOption gpofOption = ResolveEsmToggle(_FormId_OrbitalScannerToggle(), "GPOF CPSGalaxyMapScan (Orbital Scanner toggle, 0x80D)")
    If gpofOption == None
        Return
    EndIf
    If gpofOption.GetValue() < 0.5
        Return   ; setting off -> vanilla galaxy-map scan
    EndIf

    ; Same hook-armed guard as CompleteSurveyIfEnabled (issue #12): normally never executes on a real
    ; sig-scan miss (a missing hook never dispatches here — no Papyrus log line results; the signals
    ; are the load-time ERROR + notice). Defense-in-depth against a future direct invocation.
    If !CompletePlanetSurveyNative.IsOrbitalScannerHookInstalled()
        CompletePlanetSurveyNative.DebugLog("_GalaxyMapScanComplete: Orbital Scanner hook not installed this session (sig-scan miss at load — see the SFSE log) — ignoring")
        Return
    EndIf

    int fid = CompletePlanetSurveyNative.GetGalaxyScanPlanetFormId()
    If fid == 0
        Return   ; no body captured (scan target wasn't a planet, or already consumed)
    EndIf
    Planet p = Game.GetForm(fid) as Planet
    If p == None
        CompletePlanetSurveyNative.DebugLog("_GalaxyMapScanComplete: captured form is not a Planet")
        Return
    EndIf
    If p.GetSurveyPercent() >= 1.0
        Return   ; already fully surveyed — nothing to do
    EndIf
    CompletePlanetSurveyNative.IsGalaxyDataUsable()   ; first-use file read off the main thread (see _CompletePlanetCore)

    ; Issue #13 re-entrancy gate: this auto-complete dispatch touches the same _CompletePlanetForm
    ; machinery a manual command uses, so it must not fire while a chunked galaxy sweep is mid-run.
    ; On rejection the scan is SKIPPED, not deferred — the pending flag was already consumed by the
    ; poller, so this scan's auto-complete is dropped for good (deliberate: a mid-sweep scan is a
    ; rare overlap, the sweep itself likely completes the same body, and re-queueing would risk a
    ; stale completion firing long after the scan). Log-only, no player-facing toast — this can
    ; trigger on any routine star-map scan.
    int gen = CompletePlanetSurveyNative.TryBeginRun("AutoComplete (Orbital Scanner)")
    If gen == 0
        CompletePlanetSurveyNative.DebugLog("_GalaxyMapScanComplete: auto-complete SKIPPED (dropped, not re-queued) — a completion run is already in progress")
        Return
    EndIf

    ; abDiscover=true: a map-scanned body may be never-visited, so ensure its knowledge entry exists
    ; first — UNLESS it's the planet we're physically on (then skip discover to avoid evicting fresh
    ; markers, exactly as CompletePlanet does).
    Bool onIt = (Game.GetPlayer().GetCurrentPlanet() == p)
    ; Survey missions. Scanning ANOTHER body while the ship sits at an unfinished survey-mission
    ; planet: skip this one scan (the scanned planet would lose its Survey Data slate, and completing
    ; the planet you are at because you scanned a different one would be a surprise — scope -1).
    ; Scanning the mission planet itself, from there or from anywhere else, completes it and the
    ; mission is finished below.
    If !onIt && _ShipMissionBlocksRun("all", "AutoComplete (Orbital Scanner)", -1, gen, false)
        Debug.Notification("Auto-complete skipped: finish the survey mission at this planet first.")
        CompletePlanetSurveyNative.EndRun(gen, "AutoComplete (Orbital Scanner)")
        Return
    EndIf
    float surveyAfter = _CompletePlanetForm(p, "all", !onIt)
    _FinishSurveyMissions("AutoComplete (Orbital Scanner)")
    CompletePlanetSurveyNative.EndRun(gen, "AutoComplete (Orbital Scanner)")
    ; Repaint the star-map info panel in place (the panel cached its data when the scan first painted,
    ; BEFORE this completion, so without this it only updates on a manual deselect/reselect). The
    ; poller does the actual repaint next frame on the main thread.
    CompletePlanetSurveyNative.QueueStarMapRefresh()
    Debug.Notification("Planet survey: " + (surveyAfter * 100) as int + "%")
EndFunction

; Discover every not-yet-known trait on a planet, ref-free, the way the GAME discovers one (review H1).
; The game's SQ_ParentScript.DiscoverPlanetTrait does three things, and it is guard-private (the
; compiler refuses outside callers), so each step is done here through the public pieces it uses:
;   1. planet.SetTraitKnown(trait)            — the game's own native (engine ID_52155): survey %,
;                                               TRAITS panel, galaxy map
;   2. Game.RewardPlayerXP(trait XP)          — SQ_Parent.PlanetTraitXPReward (+ the skill bonus under
;                                               the game's own condition), summed into ONE award per planet
;   3. SQ_Parent.SendPlanetTraitDiscoveredEvent(planet, trait, 99, required)
;                                             — the custom event the mission-board trait missions
;                                               (MB_SurveyTrait00..25) and RQ_OE_Scan_02 /
;                                               RQ_Settlement_Scan_02 wait for. The game sends it ONLY
;                                               when a trait goes unknown -> known, so marking a trait
;                                               without it left an accepted trait mission unfinishable.
; (99 = the count the game's own remote path, OnPlayerScanPlanet, passes.) The mod's native
; MarkTraitKnownForPlanet is kept only as a fallback if the game native leaves the trait unknown. The
; in-world "0/N SCANNED" pillars resolve on arrival/re-entry (the game's own CheckForScanTargetUpdate,
; since the trait is now known). abLog=false: galaxy loops log one summary instead of a line per
; planet. Returns the count newly discovered.
int Function MarkTraits(Planet akPlanet, Keyword[] traitKeywords, bool abLog = true) global
    Form planetForm = akPlanet as Form
    SQ_ParentScript sq = None
    Actor playerRef = None
    int marked = 0
    int eventsSent = 0
    int xpTotal = 0
    int fallbacks = 0
    int i = 0
    While i < traitKeywords.Length
        Keyword kw = traitKeywords[i]
        If kw != None && !akPlanet.IsTraitKnown(kw)
            akPlanet.SetTraitKnown(kw)
            If !akPlanet.IsTraitKnown(kw)
                ; The game native did not take (unexpected) -> the mod's own engine call, as before.
                CompletePlanetSurveyNative.MarkTraitKnownForPlanet(planetForm, kw)
                fallbacks += 1
            EndIf
            If akPlanet.IsTraitKnown(kw)
                marked += 1
                If sq == None
                    sq = _SQParent()   ; resolved lazily: planets with nothing new to discover never touch it
                    playerRef = Game.GetPlayer()
                EndIf
                If sq != None
                    SQ_ParentScript:PlanetTraitData theData = sq.FindMatchingPlanetTraitForKeyword(kw, akPlanet)
                    int xpReward = sq.PlanetTraitXPReward.GetValueInt()
                    int required = 1
                    If theData != None
                        required = theData.discoverCountRequired
                        ; The game's exact bonus condition (it tests AssociatedSkill in both halves).
                        If (theData.AssociatedSkill && playerRef.HasPerk(theData.AssociatedSkill)) || (theData.AssociatedSkill02 && playerRef.HasPerk(theData.AssociatedSkill))
                            xpReward += sq.PlanetTraitXPRewardSkillBonus.GetValueInt()
                        EndIf
                    EndIf
                    xpTotal += xpReward
                    sq.SendPlanetTraitDiscoveredEvent(akPlanet, kw, 99, required)
                    eventsSent += 1
                EndIf
            EndIf
        EndIf
        i += 1
    EndWhile
    If xpTotal > 0
        Game.RewardPlayerXP(xpTotal)
    EndIf
    If abLog && marked > 0
        CompletePlanetSurveyNative.DebugLog("Traits[" + akPlanet + "]: " + marked + " newly discovered via the game's SetTraitKnown (" + fallbacks + " needed the native fallback), " + eventsSent + " SQ_PlanetTraitDiscovered events sent, " + xpTotal + " trait XP awarded")
    EndIf
    Return marked
EndFunction

; True if the category list asks for creatures (any of fauna/flora/species/creatures, or "all").
bool Function _WantsSpecies(string asCategories) global
    Return CompletePlanetSurveyNative.CategoryEnabled(asCategories, "fauna") || CompletePlanetSurveyNative.CategoryEnabled(asCategories, "flora") || CompletePlanetSurveyNative.CategoryEnabled(asCategories, "species") || CompletePlanetSurveyNative.CategoryEnabled(asCategories, "creatures")
EndFunction

; Ensure Planets Scanned >= Planets Fully Surveyed. Surveying a world implies scanning it first, and
; once a world is surveyed you can no longer scan it — so a completion that drives Fully Surveyed up
; must top Planets Scanned up too, or the character sheet shows the impossible "surveyed > scanned"
; (e.g. CompletePlanet on New Atlantis: Fully Surveyed 1, Planets Scanned stuck at 0 forever). Uses the
; game's OWN misc-stat natives (the same system the ModPCMS console command edits). Only bumps UP — it
; never reduces a player's real orbital-scan tally — and is idempotent (a no-op once scanned >= surveyed).
Function _ReconcilePlanetsScanned() global
    int scanned  = Game.QueryStat("Planets Scanned")
    int surveyed = Game.QueryStat("Planets Fully Surveyed")
    If scanned < surveyed
        Game.IncrementStat("Planets Scanned", surveyed - scanned)
    EndIf
EndFunction

; INTERNAL — the on-scan auto-complete dispatch target. The C++ poller calls this by name (no args)
; when the "auto-complete on scan" setting is on. Not a player command.
; Issue #13: gated with its OWN TryBeginRun/EndRun (calls _CompletePlanetCore directly, NOT the
; gated CompletePlanet wrapper — nesting would immediately reject itself). On rejection the scan's
; auto-complete is SKIPPED, not deferred — the pending flag was already consumed by the poller, so
; it is dropped for good (deliberate: a mid-sweep hand scan is a rare overlap, and the next scan on
; a still-incomplete planet re-queues naturally). Log-only, no player-facing toast — this can fire
; on every routine hand-scanner scan.
Function _AutoCompleteCurrentPlanet() global
    int gen = CompletePlanetSurveyNative.TryBeginRun("AutoComplete (Hand Scanner)")
    If gen == 0
        CompletePlanetSurveyNative.DebugLog("_AutoCompleteCurrentPlanet: auto-complete SKIPPED (dropped, not re-queued) — a completion run is already in progress")
        Return
    EndIf
    _CompletePlanetCore("all", gen, true)
    CompletePlanetSurveyNative.EndRun(gen, "AutoComplete (Hand Scanner)")
EndFunction
