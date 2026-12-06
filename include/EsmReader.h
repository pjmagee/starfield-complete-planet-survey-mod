#pragma once

#include <cstdint>
#include <filesystem>
#include <unordered_map>
#include <vector>

// Offline reader for the authored planet flora/fauna across ALL loaded master files.
//
// A planet's flora/fauna are authored on the PNDT record's PPBD "Per Biome Data"
// subrecords (one per biome). The engine parses them at form-load into a lazy
// CTPerBiomeData component that is empty for un-visited planets — so the only
// ref-free source for an un-visited planet is the plugin file itself. We parse the
// PNDT records' PPBD chunks directly from every configured source file, remapping
// each file's local FormIDs to runtime FormIDs (full/medium/small master index
// spaces), with later files overriding earlier ones — so DLC/Creations planets
// (ShatteredSpace.esm, SFBGS00D.esm, SFBGS050.esm, …) and DLC overrides of base
// planets resolve exactly like they do in the running game.
namespace Esm
{
    // How a plugin occupies the runtime FormID space.
    //   kFull:   index = FormID byte 3            (II XXXXXX)
    //   kMedium: FormID = FD II XXXX (8-bit index, 16-bit record id)
    //   kSmall:  FormID = FE IIIXXX  (12-bit index, 12-bit record id)
    enum class MasterType : std::uint8_t
    {
        kFull = 0,
        kMedium,
        kSmall,
    };

    // One loaded plugin: where it is on disk and where the ENGINE put it in the
    // runtime FormID space. `runtimeIndex` is the compile index within the file's
    // own type space (full byte / medium 8-bit / small 12-bit slot).
    struct SourceFile
    {
        std::filesystem::path path;
        MasterType            type {MasterType::kFull};
        std::uint16_t         runtimeIndex {0};
    };

    // Configure the files to parse, in LOAD ORDER (later files override earlier
    // ones). Call before the first GetPlanetSpecies/GetSpeciesMarkers query (the
    // parse is one-shot and cached). If never called, falls back to:
    //   1. CPS_ESM_PATHS  — ';'-separated file list treated as the whole load
    //      order; runtime indices assigned per type in list order (offline tests).
    //   2. CPS_ESM_PATH   — a single Starfield.esm (legacy offline harness).
    //   3. <exe>\Data\Starfield.esm.
    void SetSources(std::vector<SourceFile> sources);

    // planetFormID -> deduped list of flora + fauna species FormIDs for that planet.
    // All FormIDs (keys and values) are RUNTIME FormIDs.
    using PlanetSpeciesMap = std::unordered_map<std::uint32_t, std::vector<std::uint32_t>>;

    // Parse the source files once (cached, thread-safe). Returns an empty map if
    // nothing could be read. Cheap on subsequent calls.
    const PlanetSpeciesMap& GetPlanetSpecies();

    // How the one-shot parse went. Callers that decide "this planet has NO life" from ABSENCE in the
    // species map (the barren sweep) must check this first: an empty or partial map would otherwise
    // class living worlds as barren.
    struct ParseHealth
    {
        bool        completed {false};   // BuildMap ran to its end (no exception)
        bool        baseFailed {false};  // the base master (full index 0, Starfield.esm) could not be read
        std::size_t sourcesTotal {0};
        std::size_t sourcesParsed {0};
        std::size_t sourcesFailed {0};
        std::size_t planets {0};         // life planets in the species map

        // The galaxy's base data is present: safe to classify planets, as long as planets that
        // belong to a FAILED source are excluded (IsFromFailedSource).
        [[nodiscard]] bool Usable() const noexcept { return completed && !baseFailed && planets != 0; }
    };
    // Triggers the parse if it has not run yet. Returned by value (small).
    ParseHealth GetParseHealth();

    // True once the one-shot parse has finished. NEVER triggers or waits for it — for callers on a
    // game thread that must not stall (the scan hook).
    bool IsParsed() noexcept;

    // True if `runtimeFormId` lies in the runtime FormID space of a source file that could not be
    // opened / parsed (full: II......, medium: FD II ...., small: FE III...). Such a form's authored
    // data is unknown to this reader.
    bool IsFromFailedSource(std::uint32_t runtimeFormId);

    // planetFormID -> parent-star id, from the PNDT GNAM(12) subrecord's first u32 — the same id
    // the parent star's STDT DNAM carries (verified: Jemison->AlphaCentauriStar 71456,
    // Akila->CheyenneStar 72432, Kreet->NarionStar 88327). This is what groups bodies into a star
    // SYSTEM without any engine offset. CAUTION: Sol's star id is 0 (Earth/Mars/Moon all carry
    // starId 0), so 0 is a VALID id — membership is "key present in this map", never "id != 0".
    // Keys are RUNTIME FormIDs; star ids are the engine's own star-id space (NOT FormIDs, never
    // remapped).
    using PlanetStarMap = std::unordered_map<std::uint32_t, std::uint32_t>;
    const PlanetStarMap& GetPlanetStarIds();

    // The full slot+0x08 "green marker" set for one species (FLOR or NPC_), derived purely from
    // the plugin files — no game, no visiting, no live instance. This is the array the engine copies
    // into a scanned species' slot+0x08; writing it under the render key greens the species remotely.
    //
    // Derivation evaluates the AUTHORED CTDA conditions on each marker in the HandScanner catalog FLST
    // (flora 0x00160C96 / fauna 0x00160C97, including any DLC override of those lists), with leaf
    // functions resolved offline: 858 GetIsPlanetTrait -> `planetFormId`'s PNDT KWDA; 560 HasKeyword ->
    // the NPC_'s OBTS->OMOD->NKEY granted set; 14 GetActorValue -> the FLOR PRPS reproduction value;
    // 837 -> recurse into the marker's CNDF (genetics + reproduction sub-trees); 448/699 perk/display
    // funcs -> marker dropped. This reproduces the engine's slot+0x08 set EXACTLY (validated 17/17 vs
    // in-game ground truth in esm_derive_markers.py), so every green-set field (resource / biomes /
    // genetics / reproduction / temperament / health) comes out per-species and per-planet correct —
    // no hardcoded fallbacks.
    //
    // Returns an empty vector if the form is unknown / unparseable (caller leaves the species blue).
    // `planetFormId` gates flora genetics/reproduction (func 858); pass 0 for the trait-free default.
    // Both ids are RUNTIME FormIDs.
    std::vector<std::uint32_t> GetSpeciesMarkers(std::uint32_t speciesFormId,
                                                 std::uint32_t planetFormId = 0);

    // The func-699 actor-scan markers for a FAUNA species — Abilities (0x002634BF), Resistances
    // (0x002634C1), Weaknesses (0x002634C0) — derived from the creature's static ability attachments
    // (NPC_ OBTS -> OMOD NPRK -> PERK -> SPEL -> MGEF scanner keyword). These are the extra attributes
    // the LIVE HandScanner shows beyond the per-species slot+0x08 set; the mod writes them too so a
    // remotely-greened creature's panel matches a real scan. Empty for flora / no-ability fauna.
    std::vector<std::uint32_t> GetSpeciesActorMarkers(std::uint32_t speciesFormId);

    // The PERK-GATED catalog markers a real hand scan adds for this species when the player holds the
    // gating perk — the markers GetSpeciesMarkers deliberately drops. In Starfield.esm these are:
    //   flora 0x00160C96: HandScannerAnyDomesticate 0x002634BD, HandScannerAnyDiet 0x002634BB
    //                     (HasKeyword OutpostCanDomesticate 0x002AC11D AND HasPerk Skill_Botany 0x002C5557)
    //   fauna 0x00160C97: HandScannerAnyDomesticate 0x002634BD (HasKeyword 0x002AC11D AND HasPerk
    //                     Skill_Zoology 0x002C5552), HandScannerAnyNonLethalHarvest_Display 0x0023E910
    //                     (HasKeyword 0x002634BC AND HasPerk Skill_Zoology)
    // Only catalog entries whose condition block contains func 448 HasPerk are considered; each is
    // evaluated with func 448 = "param1 in playerPerks" and func 560 HasKeyword against the species'
    // own KWDA plus its OMOD-granted keywords. 0x002634BD in slot+0x08 is EXACTLY what the outpost
    // Greenhouse / Animal Husbandry candidate lists test (ID_74364 / ID_74417 via ID_83042).
    // `playerPerks` = runtime FormIDs of the perks the player has at rank >= 1 (only the gating perks
    // matter). Returns an empty vector for unknown forms or when no gated marker passes.
    std::vector<std::uint32_t> GetSpeciesPerkMarkers(std::uint32_t                     speciesFormId,
                                                     const std::vector<std::uint32_t>& playerPerks,
                                                     std::uint32_t                     planetFormId = 0);

    // Every perk (runtime FormID) a HandScanner catalog condition tests with func 448 HasPerk — the
    // perks worth checking on the player before calling GetSpeciesPerkMarkers (Skill_Botany /
    // Skill_Zoology in vanilla). Sorted, de-duplicated; empty if the catalogs failed to parse.
    std::vector<std::uint32_t> GetCatalogGatingPerks();

    // True if the species' own KWDA or an OMOD-granted keyword includes keywordFormId (runtime ids) —
    // the keyword set the live engine sees on a spawned ref of this species (e.g. FloraTypeOrganic,
    // which gates the vanilla scan-complete XP for flora).
    bool SpeciesHasKeyword(std::uint32_t speciesFormId, std::uint32_t keywordFormId);
}
