#include "PCH.h"

#include "EsmReader.h"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>  // GetModuleFileNameW, MAX_PATH (for ConfigureEsmSources)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>
#include <type_traits>
#include <unordered_map>

// Engine bindings: Address Library IDs live in CommonLibSF (RE::ID::…).
// This table seeds the versionlib PROBE only — numbers come from RE::ID::*.id(), never magic
// literals. After CheckOffsets succeeds, ResolveOffsets assigns REL::Relocation globals from
// moduleBase+RVA so OUR paths never hit IDDB/REX::FAIL. ClSF free helpers that resolve via
// REL::Relocation{ RE::ID } are only safe AFTER the same probe (same ids).
//
// Layouts: RE::BSGalaxy::PlayerKnowledge, RE::MiscStatManager, RE::BGSPlanet (see CommonLibSF).
namespace Engine
{
    using fn_get_manager_t     = std::uintptr_t (*)();
    using fn_set_trait_known_t = void (*)(std::uint32_t planetId, std::uintptr_t keyword, bool known);
    using fn_db_lookup_t = void* (*)(std::uintptr_t* container, std::uintptr_t out[4], const std::uint64_t* key);
    using fn_set_scan_flag_t = void (*)(void* subobj, std::uint32_t species_id, std::uint8_t delta, std::uint64_t zero);
    using fn_set_percent_t = void (*)(void* subobj, std::uint32_t species_id, std::uint8_t percent, std::uint64_t zero);
    using fn_aggregator_t = void (*)(void* buffer, std::uint32_t planet_id);
    using fn_buffer_free_t = void (*)(void* buffer);
    using fn_survey_notify_t = void (*)(void* ctx);
    using fn_scan_complete_t = void (*)(std::int64_t context, std::uint32_t planetId, std::uint8_t fullFlag);
    using fn_species_slot_hash_t = std::uint64_t (*)(std::uintptr_t hashmap, const void* key4);
    using fn_bstarray_grow_t = std::uint32_t* (*)(std::int64_t* header, std::uint32_t* pos, const std::uint32_t* value);
    using fn_resolve_canonical_form_t = std::uintptr_t (*)(void* form);
    using fn_refresh_starmap_t = void (*)(void* controller, std::uint32_t planetId);
    // ID_101224: Actor perk lookup -> PerkRankData* {BGSPerk* perk @+0, u8 rank @+8} or null when the
    // actor lacks the perk (Papyrus HasPerk ID_116660 = result && rank != 0). Takes the actor's own
    // perk read lock (+0x36C).
    using fn_find_perk_rank_t = void* (*)(void* actor, void* perk);
    // ID_101322: AwardXP(player, amount /*XMM1*/, reason, applyPerkMult, src, unused, unused). The
    // vanilla scan path passes (PlayerRef, *ID_909785, 0xD "Scan", 1, ref, 0, 0); Papyrus
    // RewardPlayerXP (ID_117447) passes a null src, so a null ref is a supported input.
    using fn_award_xp_t = void (*)(void* player, float amount, std::int32_t reason, bool applyPerkMult, void* src,
                                   void* unused1, void* unused2);
    // ID_83019: dispatch the ObjectScannedEvent (source ID_83018). That source has exactly THREE sinks
    // (verified 2026-12-05, Ghidra xrefs): the MiscStats handler ID_100393 (Flora/Fauna Fully Scanned,
    // Unique Creatures — reads formId/pct/newly only), BGSPlanetContentManager ID_99821 and the Scan
    // Surface activity ID_36030 (both resolve the ref handle and return when it does not resolve).
    // It does NOT reach Papyrus: OnPlayerScannedObject / OnScanned come from a different source
    // (ID_64215, hand-scanner UI only). A null ref becomes the null handle (ID_944496 == 0), which
    // never resolves. Trailing args are (pct, newly) in that order; the vanilla temp-ref path
    // (ID_52160) calls it as (planet, biome, ref, formId, 100, 1).
    using fn_fire_object_scanned_t = void (*)(std::uint32_t planetId, std::uint32_t biomeId, void* ref,
                                              std::uint32_t formId, std::uint8_t pct, std::uint8_t newly);

    // Mod-local ids CommonLibSF does not (yet) name — the real-scan side effects the species green
    // path replicates (perk-gated markers, scan XP, ObjectScannedEvent). Bound through the SAME
    // X-macro table below (probe + direct RVA), never as a bare REL::Relocation.
    namespace CpsIds
    {
        inline constexpr REL::ID FindPerkRank {101224};             // Actor -> PerkRankData* | null
        inline constexpr REL::ID AwardXP {101322};                  // player XP award (+ XP-gained event)
        inline constexpr REL::ID ScanCompleteXPReward {909785};     // float: species scan-complete XP
        inline constexpr REL::ID FireObjectScanned {83019};         // ObjectScannedEvent dispatch
        inline constexpr REL::ID FloraTypeOrganicKeyword {894885};  // DO global: FloraTypeOrganic BGSKeyword*
        inline constexpr REL::ID SpeciesScanWriter {52158};         // per-scan slot writer, called by ID_52157 (Instant Scan hook target)
    }  // namespace CpsIds

    // === Address-library ids (single source of truth = CommonLibSF RE::ID::…) ===
    // Probe + direct RVA assign (never IDDB for our bindings — avoids REX::FAIL).
#define CPS_RELOC_IDS(X)                                                                                      \
    X(GetKnowledgeManager, RE::ID::BSGalaxy::GetKnowledgeManager.id(), fn_get_manager_t)                      \
    X(MarkTraitKnownFn, RE::ID::BSGalaxy::PlayerKnowledge::MarkTraitKnown.id(), fn_set_trait_known_t)         \
    X(DbLookup, RE::ID::BSComponentDB2::Lookup.id(), fn_db_lookup_t)                                          \
    X(SetScanFlag, RE::ID::BSGalaxy::PlayerKnowledge::SetScanFlag.id(), fn_set_scan_flag_t)                   \
    X(SetScanPercent, RE::ID::BSGalaxy::PlayerKnowledge::SetScanPercent.id(), fn_set_percent_t)               \
    X(DiscriminatorId, RE::ID::BSGalaxy::PlayerKnowledge::DiscriminatorId.id(), std::uint16_t*)               \
    X(MiscStatEntryCount, RE::ID::MiscStatManager::EntryCount.id(), std::uint32_t*)                           \
    X(MiscStatTableBase, RE::ID::MiscStatManager::TableBase.id(), std::uintptr_t*)                            \
    X(MiscStatTrackingEnabled, RE::ID::MiscStatManager::TrackingEnabled.id(), std::uint8_t*)                  \
    X(MiscStatNameFloraFullyScanned, RE::ID::MiscStatManager::NameFloraFullyScanned.id(), std::uintptr_t*)    \
    X(MiscStatNameFaunaFullyScanned, RE::ID::MiscStatManager::NameFaunaFullyScanned.id(), std::uintptr_t*)    \
    X(MiscStatNameUniqueCreatures, RE::ID::MiscStatManager::NameUniqueCreatures.id(), std::uintptr_t*)        \
    X(SurveyAggregator, RE::ID::Survey::Aggregator.id(), fn_aggregator_t)                                     \
    X(SurveyBufferFree, RE::ID::Survey::AggregatorBufferFree.id(), fn_buffer_free_t)                          \
    X(SurveyCheckNotify, RE::ID::Survey::CheckNotify.id(), fn_survey_notify_t)                                \
    X(ScanCompletePlanet, RE::ID::Survey::ScanCompletePlanet.id(), fn_scan_complete_t)                        \
    X(HashSpeciesSlot, RE::ID::BSGalaxy::PlayerKnowledge::HashSpeciesSlot.id(), fn_species_slot_hash_t)       \
    X(BSTArrayU32Grow, RE::ID::BSTArray::U32PushGrow.id(), fn_bstarray_grow_t)                                \
    X(ResolveCanonicalForm, RE::ID::ScannableComponent::ResolveCanonicalForm.id(), fn_resolve_canonical_form_t) \
    X(AllFormsMap, RE::ID::TESForm::AllFormsMap.id(), std::uintptr_t*)                                        \
    X(RefreshStarMapPanelData, RE::ID::StarMap::RefreshPanelData.id(), fn_refresh_starmap_t)                  \
    X(PlayerSingleton, RE::ID::PlayerCharacter::Singleton.id(), void**)                                       \
    X(FindPerkRank, CpsIds::FindPerkRank.id(), fn_find_perk_rank_t)                                           \
    X(AwardXP, CpsIds::AwardXP.id(), fn_award_xp_t)                                                           \
    X(ScanCompleteXPReward, CpsIds::ScanCompleteXPReward.id(), float*)                                        \
    X(FireObjectScanned, CpsIds::FireObjectScanned.id(), fn_fire_object_scanned_t)                            \
    X(FloraTypeOrganicKeyword, CpsIds::FloraTypeOrganicKeyword.id(), RE::TESForm**)

#define CPS_HOOKSITE_IDS(X)                                                            \
    X(ProgressUpdater, RE::ID::BGSPlanet::ProgressUpdater.id())                        \
    X(ScanLevelWriter, RE::ID::BGSPlanet::ScanLevelWriter.id())                        \
    X(SpeciesScanWriter, CpsIds::SpeciesScanWriter.id())                               \
    X(StarMapScanHandler, RE::ID::StarMap::ScanHandler.id())

#define CPS_PROBEONLY_IDS(X)                                                          \
    X(GameVM_Singleton, RE::ID::GameVM::Singleton.id())                               \
    X(UI_Singleton, RE::ID::UI::Singleton.id())                                       \
    X(UI_IsMenuOpen, RE::ID::UI::IsMenuOpen.id())                                     \
    X(TESDataHandler_Singleton, RE::ID::TESDataHandler::Singleton.id())               \
    X(GameSettings_Singleton, RE::ID::GameSettingCollection::Singleton.id())          \
    X(GameSettings_GetSetting, RE::ID::GameSettingCollection::GetSetting.id())        \
    X(TESForm_LookupByID, RE::ID::TESForm::LookupByID.id())                           \
    X(StringPool_GetEntry, RE::ID::BSStringPool::GetEntry.id())                       \
    X(StringPool_Release, RE::ID::BSStringPool::Entry::Release.id())                  \
    X(StringPool_BucketTable, RE::ID::BSStringPool::BucketTable::GetSingleton.id())

#define CPS_CRITICAL_IDS(X3, X2) CPS_RELOC_IDS(X3) CPS_HOOKSITE_IDS(X2) CPS_PROBEONLY_IDS(X2)

    namespace Ids
    {
        enum class Idx : std::size_t
        {
#define CPS_X3(name, id, type) name,
#define CPS_X2(name, id) name,
            CPS_CRITICAL_IDS(CPS_X3, CPS_X2)
#undef CPS_X3
#undef CPS_X2
                kCount
        };
    }  // namespace Ids

    inline constexpr std::uint64_t kCriticalOffsetIds[] = {
#define CPS_X3(name, id, type) id,
#define CPS_X2(name, id) id,
        CPS_CRITICAL_IDS(CPS_X3, CPS_X2)
#undef CPS_X3
#undef CPS_X2
    };
    inline constexpr std::size_t kCriticalIdCount = std::size(kCriticalOffsetIds);
    inline constexpr std::size_t kRelocIdCount    = [] {
        std::size_t n = 0;
#define CPS_X3(name, id, type) ++n;
        CPS_RELOC_IDS(CPS_X3)
#undef CPS_X3
        return n;
    }();
    static_assert(kCriticalIdCount == static_cast<std::size_t>(Ids::Idx::kCount),
                  "critical-id array out of sync with the Idx enum");

    static_assert(RE::ID::BSGalaxy::GetKnowledgeManager.id() == 126578ull);
    static_assert(RE::ID::BSGalaxy::PlayerKnowledge::MarkTraitKnown.id() == 52155ull);
    static_assert(RE::ID::BSComponentDB2::Lookup.id() == 126806ull);
    static_assert(RE::ID::BSGalaxy::PlayerKnowledge::SetScanFlag.id() == 124898ull);
    static_assert(RE::ID::BSGalaxy::PlayerKnowledge::SetScanPercent.id() == 124899ull);
    static_assert(RE::ID::BSGalaxy::PlayerKnowledge::DiscriminatorId.id() == 938333ull);
    static_assert(RE::ID::MiscStatManager::EntryCount.id() == 889375ull);
    static_assert(RE::ID::MiscStatManager::TableBase.id() == 889377ull);
    static_assert(RE::ID::MiscStatManager::TrackingEnabled.id() == 894532ull);
    static_assert(RE::ID::MiscStatManager::NameFloraFullyScanned.id() == 923219ull);
    static_assert(RE::ID::MiscStatManager::NameFaunaFullyScanned.id() == 923220ull);
    static_assert(RE::ID::MiscStatManager::NameUniqueCreatures.id() == 923223ull);
    static_assert(RE::ID::Survey::Aggregator.id() == 1016657ull);
    static_assert(RE::ID::Survey::AggregatorBufferFree.id() == 65318ull);
    static_assert(RE::ID::Survey::CheckNotify.id() == 97853ull);
    static_assert(RE::ID::Survey::ScanCompletePlanet.id() == 102650ull);
    static_assert(RE::ID::BSGalaxy::PlayerKnowledge::HashSpeciesSlot.id() == 124901ull);
    static_assert(RE::ID::BSTArray::U32PushGrow.id() == 35755ull);
    static_assert(RE::ID::ScannableComponent::ResolveCanonicalForm.id() == 83006ull);
    static_assert(RE::ID::TESForm::AllFormsMap.id() == 883341ull);
    static_assert(RE::ID::StarMap::RefreshPanelData.id() == 93988ull);
    static_assert(RE::ID::BGSPlanet::ProgressUpdater.id() == 52157ull);
    static_assert(RE::ID::BGSPlanet::ScanLevelWriter.id() == 52173ull);
    static_assert(CpsIds::SpeciesScanWriter.id() == 52158ull);
    static_assert(RE::ID::StarMap::ScanHandler.id() == 94011ull);
    static_assert(RE::ID::PlayerCharacter::Singleton.id() == 922868ull);
    static_assert(CpsIds::FindPerkRank.id() == 101224ull);
    static_assert(CpsIds::AwardXP.id() == 101322ull);
    static_assert(CpsIds::ScanCompleteXPReward.id() == 909785ull);
    static_assert(CpsIds::FireObjectScanned.id() == 83019ull);
    static_assert(CpsIds::FloraTypeOrganicKeyword.id() == 894885ull);
    static_assert(RE::BSGalaxy::kKnowledgeDbOffset == 0x8B0);
    static_assert(RE::BSGalaxy::PlayerKnowledge::kMapOffset == 0x268);
    static_assert(RE::BSGalaxy::PlayerKnowledge::kLookupNotFound == 0xfe0);
    static_assert(RE::BSGalaxy::PlayerKnowledge::kPlanetFormKnowledgeIdOffset == 0x54);
    static_assert(RE::BGSPlanet::kSurveyNotifyReasonOffset == 0x08);
    static_assert(RE::MiscStatManager::kEntryStride == 0x20);
    static_assert(RE::MiscStatManager::kEntryValueOffset == 0x10);

#define CPS_X3(name, id, type) inline REL::Relocation<type> name;
    CPS_RELOC_IDS(CPS_X3)
#undef CPS_X3

    inline std::uintptr_t                              g_moduleBase {0};
    inline std::array<std::uint32_t, kCriticalIdCount> g_criticalRva {};

    inline std::uintptr_t CriticalAddress(Ids::Idx idx)
    {
        return g_moduleBase + g_criticalRva[static_cast<std::size_t>(idx)];
    }

    using PK = RE::BSGalaxy::PlayerKnowledge;

    constexpr std::size_t kPlanetIdOffset       = PK::kPlanetFormKnowledgeIdOffset;
    constexpr std::size_t kManagerDbOffset      = RE::BSGalaxy::kKnowledgeDbOffset;
    constexpr std::size_t kDbContainerOffset    = PK::kMapOffset;
    constexpr std::size_t kBucketOffsetTableOff = PK::kBucketOffsetTable;
    constexpr std::size_t kEntrySubobjOffset    = PK::kEntrySubobjOffset;
    // TESForm formID field (aggregator ptr-array entries).
    constexpr std::size_t kFormPtrFormIdOffset  = 0x28;

    constexpr std::uintptr_t kDbLookupNotFound = PK::kLookupNotFound;
    constexpr std::uint32_t  kInvalidFormId       = 0xFFFFFFFFu;
    constexpr std::uint8_t   kDefaultScanDelta    = 100;
    // The highest hand-scan count the game can require for one species: the larger of the two
    // iHandScanner{Animal,Plants}CountBase values captured at load (vanilla 8/8; perks only LOWER the
    // requirement). The game does not store "fully scanned": it compares the stored count with the
    // CURRENT requirement every time it looks (aggregator ID_97851: count >= ID_69506/69507()), so a
    // species scanned once by an older version of this mod, which lowered the requirement to 1
    // (count 1, percent 100), does not count under the real requirement. A count at or above this
    // value is complete under any perk state. Found in-game 2026-12-06 (Akila dropped 59/59 -> 56/59
    // with the old Instant Scan off and came back with it on).
    inline std::atomic<std::int32_t> g_strictScanCount {8};
    inline std::uint8_t StrictScanCount() noexcept
    {
        return static_cast<std::uint8_t>(std::clamp(g_strictScanCount.load(std::memory_order_relaxed), 1,
                                                    static_cast<std::int32_t>(kDefaultScanDelta)));
    }
    constexpr std::uint8_t   kScanPercentComplete = 100;
    constexpr std::uint8_t   kMaxScanDelta        = 255;

    constexpr std::uint8_t kX86CallOpcode     = 0xE8;
    constexpr std::size_t  kX86CallInsnLength = 5;

    // Aggregator buffer spans (Survey::Aggregator) — mod-local until a full engine type exists.
    constexpr std::size_t kAggUintSpan0Begin = 0x218;
    constexpr std::size_t kAggUintSpan0End   = 0x220;
    constexpr std::size_t kAggUintSpan1Begin = 0x230;
    constexpr std::size_t kAggUintSpan1End   = 0x238;
    constexpr std::size_t kAggPtrSpan0Begin  = 0x1e8;
    constexpr std::size_t kAggPtrSpan0End    = 0x1f0;
    constexpr std::size_t kAggPtrSpan1Begin  = 0x200;
    constexpr std::size_t kAggPtrSpan1End    = 0x208;
    // The engine's own survey TOTALS inside the same buffer — exactly what ID_97853 and ID_52157 read
    // right after the aggregator call (decompile: buffer @local_288/local_298, ints @+0x1C0/+0x1C4,
    // float @+0x1CC). scanned == total is the engine's "fully surveyed" test.
    constexpr std::size_t kAggScannedCountOff = 0x1c0;  // int: survey items scanned
    constexpr std::size_t kAggTotalCountOff   = 0x1c4;  // int: survey items total
    constexpr std::size_t kAggPercentOff      = 0x1cc;  // float: 0..1
    // ID_97853 / ID_52157 scale the 0..1 percent by this (ID_500678) for the ctx prev-pct field.
    constexpr float kSurveyPercentScale = 100.0f;

    constexpr std::size_t   kSpeciesHashmapOff        = PK::kSpeciesHashmapOff;
    constexpr std::size_t   kSpeciesSlotsPtrOff       = PK::kSpeciesSlotsPtrOff;
    constexpr std::size_t   kSpeciesHashEndOff        = PK::kSpeciesHashEndOff;
    constexpr std::size_t   kSpeciesSlotStride        = PK::kSpeciesSlotStride;
    constexpr std::size_t   kSpeciesSlotArrBeginOff   = offsetof(PK::SpeciesSlot, arrBegin);
    constexpr std::size_t   kSpeciesSlotArrEndOff     = offsetof(PK::SpeciesSlot, arrEnd);
    constexpr std::size_t   kSpeciesSlotArrCapOff     = offsetof(PK::SpeciesSlot, arrCap);
    constexpr std::size_t   kSpeciesSlotPercentOff    = offsetof(PK::SpeciesSlot, percent);
    constexpr std::size_t   kSpeciesSlotScanFlagOff   = offsetof(PK::SpeciesSlot, scanFlag);
    constexpr std::uint32_t kSpeciesSlotAttrKnownBits = PK::kAttributeKnownBitsMask;
    // Universal marker FormIDs present on every dumped species (fallback when ESM derivation is empty).
    constexpr std::uint32_t kUniversalMarkerA    = 0x0023E90Du;
    constexpr std::uint32_t kUniversalMarkerB    = 0x002634BEu;
    constexpr std::size_t   kMaxSpeciesAttrBytes = 0x400;
    // PerkRankData (ID_101224 result): BGSPerk* @+0x00, u8 rank @+0x08.
    constexpr std::size_t   kPerkRankDataRankOff = 0x08;
    // AwardXP reason passed by the vanilla species scan (ID_52158 -> ID_101322).
    constexpr std::int32_t  kXPReasonScan        = 0xD;
    // Sanity cap on the per-species scan XP GMST before multiplying (vanilla is a small value).
    constexpr float         kMaxScanXPPerSpecies = 10000.0f;

    std::uintptr_t GetKnowledgeDB()
    {
        const auto manager = GetKnowledgeManager();
        if (!manager)
            return 0;
        return *reinterpret_cast<std::uintptr_t*>(manager + kManagerDbOffset);
    }

    std::uint32_t ReadPlanetId(const RE::TESForm* planetForm)
    {
        if (!planetForm)
            return 0;
        return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::uint8_t*>(planetForm) +
                                                       kPlanetIdOffset);
    }

    // push_back one u32 onto a species slot's marker BSTArray, matching the engine's inline push_back
    // (BSTArrayU32Grow = ID_35755, the engine grow path — see the type alias docs above).
    // slotAddr = the slot base (subobj+kSpeciesSlotsPtrOff + idx*kSpeciesSlotStride);
    // header {begin, end, cap} at the named slot offsets. Engine-owned alloc -> safe teardown.
    void PushSpeciesAttr(std::uintptr_t slotAddr, std::uint32_t id)
    {
        auto* const end = *reinterpret_cast<std::uint32_t**>(slotAddr + kSpeciesSlotArrEndOff);
        auto* const cap = *reinterpret_cast<std::uint32_t**>(slotAddr + kSpeciesSlotArrCapOff);
        if (end == cap)  // full (incl. empty 0==0) -> engine grow + insert
        {
            std::uint32_t v = id;
            BSTArrayU32Grow(reinterpret_cast<std::int64_t*>(slotAddr + kSpeciesSlotArrBeginOff), end, &v);
        }
        else  // spare capacity -> in-place append
        {
            *end = id;
            *reinterpret_cast<std::uint32_t**>(slotAddr + kSpeciesSlotArrEndOff) = end + 1;
        }
    }

    bool MarkTraitKnown(std::uint32_t planetId, RE::BGSKeyword* keyword)
    {
        if (!planetId || !keyword)
            return false;
        // RE::ID::BSGalaxy::PlayerKnowledge::MarkTraitKnown — reloc must not share this wrapper's name.
        MarkTraitKnownFn(planetId, reinterpret_cast<std::uintptr_t>(keyword), true);
        return true;
    }

    // ID_83006: resolve a species base FORM to its CANONICAL form. This is the missing piece.
    // The outline renderer hashes the canonical id stamped into a scanned instance's
    // ScannableComponent +0x24, which the engine computes as *(uint32*)(ID_83006(base)+0x28)
    // (scan-component-lifecycle.txt:33-35, scan-inner.txt:63-84). We were writing +0x21 under the
    // RAW ESM form id, but the renderer keys on this canonical id instead -> survey reads 100%
    // (authored-array walk) yet the outline stays BLUE. ID_83006 is FORM-level (gate ID_64338,
    // then form+0xC8 base component -> vtable[0x428] -> canonical form), so it is computable
    // OFF-PLANET from the ESM species form with NO live instance. If the canonical is
    // species-stable (shared across a species' biome variants), writing +0x21 under it greens the
    // wild creatures galaxy-wide. Returns 0 when the form isn't scannable / has no canonical.
    std::uint32_t CanonicalFormId(RE::TESForm* form)
    {
        if (!form)
            return 0;
        // ID_83006 faults on forms that don't satisfy its internal gate in this build (it took
        // an access violation and latched the whole session's natives). Catch LOCALLY (/EHa) and
        // fall back to the raw id, so one bad form degrades to "no canonical" instead of killing
        // the pass. This converts the crash into per-species diagnostics.
        try
        {
            const auto canonForm = ResolveCanonicalForm(form);
            if (!canonForm)
                return 0;
            return *reinterpret_cast<std::uint32_t*>(canonForm + kFormPtrFormIdOffset);
        }
        catch (...)
        {
            return 0;
        }
    }

    // Directly increment the scan-flag byte at per-planet component value's
    // species array entry for `speciesFormId`. This is the byte that ID_97851
    // reads to compute GetSurveyPercent — the only thing that matters.
    //
    // Returns 1 on success, 0 if planet not found in DB, -1 on null/invalid inputs.
    // Resolve the per-planet survey component "subobj" in the knowledge DB.
    //   subobj = entry + 0x20, where entry = out[2] + *(u16*)(out[2] + 0x12 + out[3]*4).
    // The species scan table lives at subobj+0x18 (keys) / subobj+0x40 (data); each 0x30-stride
    // entry has the PERCENT byte at +0x20 and the SCAN-FLAG byte at +0x21. subobj+0x00 itself is
    // the planet-level "attribute known" bitmask (bits read by ID_52151 / GetSurveyPercent).
    // Returns nullptr if the planet has no entry yet (create still pending / never discovered).
    std::uint8_t* ResolvePlanetSubobj(std::uintptr_t db, std::uint32_t planetId)
    {
        if (!db || !planetId)
            return nullptr;
        // 64-bit key: (survey_discriminator << 48) | (planet_id << 16).
        const std::uint16_t disc = *DiscriminatorId.get();
        const std::uint64_t key =
            (static_cast<std::uint64_t>(disc) << 48) | (static_cast<std::uint64_t>(planetId) << 16);

        std::uintptr_t out[4]    = {0, 0, 0, kDbLookupNotFound};
        auto           container = reinterpret_cast<std::uintptr_t*>(db + kDbContainerOffset);
        DbLookup(container, out, &key);
        if (out[3] == kDbLookupNotFound && out[2] == 0)
            return nullptr;

        const auto base            = reinterpret_cast<std::uint8_t*>(out[2]);
        const auto ushortOffsetPtr = reinterpret_cast<std::uint16_t*>(base + kBucketOffsetTableOff + out[3] * 4);
        const auto entryPtr        = base + *ushortOffsetPtr;
        return entryPtr + kEntrySubobjOffset;
    }

    // Set the planet-level "attribute known" bits (magnetosphere / resources / atmosphere /
    // gravity / temperature / water etc.) that gate a large cluster of GetSurveyPercent's
    // categories. ID_97851 reads bits 0,1,2 of the bitmask at entry+0x20 (== subobj+0x00):
    // bit0 selects the +0x24 "DV" value, bits 1,2 (-> struct 0x1b0/0x1b1) gate the binary
    // attribute categories. Setting the low 3 bits marks every scan-revealed attribute known.
    // This is what a barren body (no species) needs to reach 100%. Returns true if applied.
    bool SetPlanetAttributeBits(std::uint32_t planetId)
    {
        const auto db     = GetKnowledgeDB();
        auto       subobj = ResolvePlanetSubobj(db, planetId);
        if (!subobj)
            return false;
        // subobj+0x00 is the attribute bitmask. OR in the low 3 "known" bits. Idempotent.
        *reinterpret_cast<std::uint32_t*>(subobj) |= static_cast<std::uint32_t>(kSpeciesSlotAttrKnownBits);
        return true;
    }

    // One species/resource slot's scan state on a planet's knowledge subobj. The engine's per-scan
    // writer (ID_52158 -> ID_124898) adds ONE to the count byte (+0x21) per scan and keeps the percent
    // byte (+0x20) at min(100, count / required), so:
    //   count == 0                 never scanned (or no slot yet)
    //   count != 0, percent < 100  PARTLY scanned by hand — NOT complete
    //   count != 0, percent >= 100 fully scanned
    // (+0x21 is a COUNT, not a flag: treating any non-zero count as "fully scanned" made the mod finish
    // a partly scanned species with no XP / Statistics / event — review finding M3.)
    struct SpeciesSlotState
    {
        bool         exists {false};
        std::uint8_t count {0};
        std::uint8_t percent {0};

        [[nodiscard]] bool Untouched() const noexcept { return count == 0; }
        // The game has reported this species fully scanned at some point (percent byte at 100).
        [[nodiscard]] bool Complete() const noexcept { return count != 0 && percent >= kScanPercentComplete; }
        // Complete AND the count satisfies the strictest requirement, so it stays complete whatever
        // perks the player holds. Only a DURABLE slot is left untouched by the completion.
        [[nodiscard]] bool Durable() const noexcept { return Complete() && count >= StrictScanCount(); }
        // Reported complete, but only under a lowered requirement (an older version's one-scan mode):
        // the count is topped up SILENTLY — the game already sent its event / XP / Statistics for it.
        [[nodiscard]] bool NeedsTopUp() const noexcept { return Complete() && !Durable(); }
    };

    // Pure read; a null subobj / missing slot reads as the default (never scanned) state.
    SpeciesSlotState ReadSpeciesSlotState(void* subobj, std::uint32_t key)
    {
        SpeciesSlotState st;
        if (!subobj || !key)
            return st;
        const auto base    = reinterpret_cast<std::uintptr_t>(subobj);
        const auto hashmap = base + kSpeciesHashmapOff;
        const auto hashEnd = *reinterpret_cast<std::uint64_t*>(base + kSpeciesHashEndOff);
        const auto slots   = *reinterpret_cast<std::uintptr_t*>(base + kSpeciesSlotsPtrOff);
        if (!slots)
            return st;
        const auto idx = HashSpeciesSlot(hashmap, &key);
        if (idx == hashEnd)
            return st;  // no slot yet
        const auto slotAddr = slots + idx * kSpeciesSlotStride;
        st.exists           = true;
        st.count            = *reinterpret_cast<std::uint8_t*>(slotAddr + kSpeciesSlotScanFlagOff);
        st.percent          = *reinterpret_cast<std::uint8_t*>(slotAddr + kSpeciesSlotPercentOff);
        return st;
    }

    // Mark one species/resource form scanned on a planet. `cachedSubobj` is the planet's knowledge
    // subobj when the caller already resolved it once (issue #9 — avoid a DbLookup per species);
    // pass nullptr to resolve here (null-checked fallback for callers without a cache).
    // A slot that is ALREADY fully scanned is left untouched and reported as success (review finding
    // L1: every run used to add `delta` to the count byte again — 100, 200, 255 — which is save data no
    // vanilla scan produces).
    int MarkSpeciesScannedForPlanet(std::uint32_t planetId, std::uint32_t speciesFormId, std::uint8_t delta,
                                    std::uint8_t* cachedSubobj = nullptr)
    {
        if (!planetId || !speciesFormId)
            return -1;

        std::uint8_t* subobj = cachedSubobj;
        if (!subobj)
        {
            const auto db = GetKnowledgeDB();
            if (!db)
                return -1;
            subobj = ResolvePlanetSubobj(db, planetId);
        }
        if (!subobj)
            return 0;

        if (ReadSpeciesSlotState(subobj, speciesFormId).Durable())
            return 1;  // already fully scanned under any requirement — no repeat write (L1)

        // Set BOTH bytes the engine's real scan sets: the scan count (+0x21) and the percent byte
        // (+0x20, the per-species %).
        SetScanFlag(subobj, speciesFormId, delta, 0);
        SetScanPercent(subobj, speciesFormId, Engine::kScanPercentComplete, 0);
        return 1;
    }

    // INSTANT SCAN top-up: a slot the game completed under a LOWERED requirement (count below the
    // normal requirement, percent already 100) gets its count raised to EXACTLY the normal requirement
    // — one scan stored as the X scans the game normally needs, the same bytes a player who scanned it
    // X times would have. Uses the engine's own count writer (it adds); the percent byte is already
    // 100. Silent: no event, no XP, no Statistics (the game sent those when the scan completed it).
    bool TopUpSpeciesSlot(std::uint8_t* subobj, std::uint32_t key, const SpeciesSlotState& st)
    {
        if (!subobj || !key || !st.NeedsTopUp())
            return false;
        const std::uint8_t need = StrictScanCount();
        if (st.count >= need)
            return false;
        SetScanFlag(subobj, key, static_cast<std::uint8_t>(need - st.count), 0);
        return true;
    }

    // Inverse of Esm::GetPlanetSpecies() (planetId -> [speciesFid]): speciesFid -> [planetId].
    // Built once and cached. The atomic galaxy green spawns ONE live instance per unique species,
    // then greens it on every planet that hosts it — this map is that "every planet" list.
    const std::unordered_map<std::uint32_t, std::vector<std::uint32_t>>& GetSpeciesToPlanets()
    {
        static std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> inv;
        static std::once_flag                                               once;
        std::call_once(once, [] {
            for (const auto& [planetId, species] : Esm::GetPlanetSpecies())
                for (const auto fid : species)
                    inv[fid].push_back(planetId);
            spdlog::info("GetSpeciesToPlanets: {} unique species -> planet lists", inv.size());
        });
        return inv;
    }

    // Iterate every form ID the engine's aggregator tracks for a planet.
    // Runs the aggregator, walks the four span pairs (two uint32[], two TESForm*[]),
    // calls `fn(formId)` for each valid entry, then frees the buffer.
    template <typename Fn>
    void ForEachAggregatedFormId(std::uint32_t planetId, Fn&& fn, const char* diagTag = nullptr)
    {
        alignas(16) std::uint8_t buf[0x400] {};
        SurveyAggregator(buf, planetId);

        // Diagnostic: raw element count per span. A wrong span offset on a new
        // game build shows up here as 0 or an absurd length while sibling spans
        // look normal — the signature of planet-specific partial completion.
        std::size_t spanLen[4] = {0, 0, 0, 0};
        int         spanIdx    = 0;

        auto scanUint = [&](std::size_t beginOff, std::size_t endOff)
        {
            const auto* begin   = *reinterpret_cast<std::uint32_t* const*>(buf + beginOff);
            const auto* end     = *reinterpret_cast<std::uint32_t* const*>(buf + endOff);
            spanLen[spanIdx++]  = (begin && end && end >= begin) ? static_cast<std::size_t>(end - begin) : 0;
            for (auto p = begin; p && p != end; ++p)
            {
                if (*p && *p != kInvalidFormId)
                    fn(*p);
            }
        };
        auto scanPtr = [&](std::size_t beginOff, std::size_t endOff)
        {
            const auto* begin   = *reinterpret_cast<std::uintptr_t* const*>(buf + beginOff);
            const auto* end     = *reinterpret_cast<std::uintptr_t* const*>(buf + endOff);
            spanLen[spanIdx++]  = (begin && end && end >= begin) ? static_cast<std::size_t>(end - begin) : 0;
            for (auto p = begin; p && p != end; ++p)
            {
                if (!*p)
                    continue;
                auto fid = *reinterpret_cast<const std::uint32_t*>(*p + kFormPtrFormIdOffset);
                if (fid && fid != kInvalidFormId)
                    fn(fid);
            }
        };

        scanUint(kAggUintSpan0Begin, kAggUintSpan0End);
        scanUint(kAggUintSpan1Begin, kAggUintSpan1End);
        scanPtr(kAggPtrSpan0Begin, kAggPtrSpan0End);
        scanPtr(kAggPtrSpan1Begin, kAggPtrSpan1End);

        if (diagTag)
            spdlog::debug("{}: aggregator spans uint0={} uint1={} ptr0={} ptr1={}",
                         diagTag, spanLen[0], spanLen[1], spanLen[2], spanLen[3]);

        SurveyBufferFree(buf);
    }

    // Mark every species & resource the game tracks for this planet as scanned, by
    // bumping each one's scan-flag byte. Uses the engine's own aggregator to enumerate
    // the tracked form IDs. Traits are deliberately NOT touched here — they live in a
    // separate "known" bitmask and are handled by the trait path (SetTraitKnown /
    // Papyrus MarkTraits); a keyword's scan-flag byte is meaningless to the survey %.
    //
    // Returns the number of species/resource forms marked.
    int MarkEverythingForPlanet(std::uint32_t planetId, std::uint8_t delta, bool includeSpecies = true)
    {
        if (!planetId)
            return 0;

        // Resolve the planet subobj ONCE for every species/resource write (issue #9). Fallback inside
        // MarkSpeciesScannedForPlanet re-resolves only when this is null (no knowledge entry yet).
        const auto    db           = GetKnowledgeDB();
        std::uint8_t* cachedSubobj = db ? ResolvePlanetSubobj(db, planetId) : nullptr;

        int marked = 0;
        int seen   = 0;
        ForEachAggregatedFormId(planetId, [&](std::uint32_t fid)
        {
            ++seen;
            auto* form = RE::TESForm::LookupByID(fid);
            if (form)
            {
                const auto ft = form->GetFormType();
                if (ft == RE::FormType::kKYWD)
                    return;  // trait keyword — handled by the trait path, not as a species
                // "resources" category purity: when species are excluded, skip flora (FLOR) and
                // fauna (NPC_) so a resources-only completion never marks species scan flags. The
                // green path (MarkEsmSpeciesForPlanet / +0x08 build) is the ONLY thing that should
                // touch species — otherwise "resources" leaves flora/fauna scanned-but-blue.
                if (!includeSpecies && (ft == RE::FormType::kFLOR || ft == RE::FormType::kNPC_))
                    return;
            }
            else if (!includeSpecies)
            {
                // Resources-purity null-form guard: an aggregator fid that does NOT resolve can be a
                // species the live lookup can't see — the leak that let "resources" scan SOME flora/fauna
                // ("and not all of them" = only the unresolved ones; resolved species are skipped above).
                // In the resources path, mark ONLY resolved non-species forms. (The full sweep includes
                // species, so it still marks unresolved fids — that path wants them.)
                return;
            }
            if (MarkSpeciesScannedForPlanet(planetId, fid, delta, cachedSubobj) == 1)
                ++marked;
        });
        // seen > marked => the DB lookup missed some forms; seen == 0 => the aggregator
        // returned nothing for this planet. debug-level: the galaxy sweep calls this
        // ~1798x, so keep it out of the default log.
        spdlog::debug("MarkEverythingForPlanet: planetId=0x{:08X} seen={} marked={}",
                      planetId, seen, marked);
        return marked;
    }

    // The ENGINE's survey totals for a planet (its aggregator, ID_1016657) — the numbers the game's
    // own survey check decides on. `ok` is false when the read faulted (then nothing else is valid).
    // `hasEntry` is false when the planet has no knowledge entry yet (never discovered): nothing can
    // be scanned on it, so it is "not complete" by definition and the aggregator is NOT called — the
    // game itself only ever aggregates a planet after its entry exists, so we don't either.
    struct SurveyTotals
    {
        bool  ok {false};
        bool  hasEntry {false};
        int   scanned {0};
        int   total {0};
        float percent {0.0f};  // 0..1

        // The engine's exact "fully surveyed" test (ID_97853: local_c8 == local_c4), on real totals.
        // total <= 0 is never treated as complete here — the engine's own check then decides.
        [[nodiscard]] bool Complete() const noexcept { return ok && hasEntry && total > 0 && scanned == total; }
    };

    SurveyTotals ReadSurveyTotals(std::uint32_t planetId)
    {
        SurveyTotals t;
        if (!planetId)
            return t;
        try
        {
            const auto db = GetKnowledgeDB();
            if (!db)
                return t;  // ok stays false
            if (!ResolvePlanetSubobj(db, planetId))
            {
                t.ok = true;  // no entry -> nothing scanned -> not complete; no aggregator call
                return t;
            }
            t.hasEntry = true;
            alignas(16) std::uint8_t buf[0x400] {};
            SurveyAggregator(buf, planetId);
            t.scanned = *reinterpret_cast<const std::int32_t*>(buf + kAggScannedCountOff);
            t.total   = *reinterpret_cast<const std::int32_t*>(buf + kAggTotalCountOff);
            t.percent = *reinterpret_cast<const float*>(buf + kAggPercentOff);
            SurveyBufferFree(buf);
            t.ok = true;
        }
        catch (...)
        {
            spdlog::warn("ReadSurveyTotals: aggregator faulted for planet 0x{:08X}", planetId);
        }
        return t;
    }

    enum class SurveyNotify
    {
        kSkippedAlreadyComplete,  // planet was fully surveyed BEFORE the write -> no call, no re-fire
        kSkippedNoTotals,         // the pre-write totals could not be read -> no call (fail closed)
        kCalled,                  // ID_97853 ran; it fires survey-complete iff scanned == total now
    };

    // Run the game's survey check (ID_97853) after a write, the way the vanilla scan updater
    // (ID_52157) does: with the planet's survey totals captured BEFORE the write. The engine's check
    // fires the survey-complete event (Survey Data slate, survey XP, Planets Fully Surveyed) whenever
    // scanned == total at call time and has NO memory of having fired before — the caller's
    // "was already complete" flag is its only dedupe. So:
    //   - `before` complete  -> do not call at all (exactly what ID_52157's ctx+9 flag does). This is
    //     what stops a re-run on a finished planet from inflating Planets Fully Surveyed (M2).
    //   - otherwise          -> call; the ENGINE decides from its own totals whether the planet is now
    //     complete. The mod's own bookkeeping (slots built / appended / "fully marked") no longer
    //     decides, so a planet that reaches 100% always gets its event (M1).
    // Every native that writes survey state takes `before` at entry and calls this at exit, so
    // whichever write tips the planet over fires exactly once.
    //
    // ctx (ID_97853): planetId @+0, float prev-pct @+4, reason byte @+8, already-complete byte @+9.
    // The reason stays 0 ("Unknown") on purpose: a non-zero reason also dispatches the survey-PROGRESS
    // event (source ID_64214), whose only listeners are the hand-scanner UI model and telemetry — no
    // script and no Statistics counter — and this runs on a Papyrus thread, where UI sinks do not
    // belong. Known difference 5 (no progress event) is therefore kept, deliberately.
    // `quiet`: galaxy sweeps log at DEBUG (one INFO line per planet would be ~1,800 lines).
    SurveyNotify NotifySurveyProgress(std::uint32_t planetId, const SurveyTotals& before, const char* who,
                                      bool quiet = false)
    {
        if (!planetId)
            return SurveyNotify::kSkippedNoTotals;
        const auto level = quiet ? spdlog::level::debug : spdlog::level::info;
        if (!before.ok)
        {
            spdlog::warn("SurveyCheck[{}]: planet 0x{:08X} — pre-write totals unreadable, survey check NOT run",
                         who, planetId);
            return SurveyNotify::kSkippedNoTotals;
        }
        if (before.Complete())
        {
            spdlog::log(level,
                        "SurveyCheck[{}]: planet 0x{:08X} already at 100% before this step ({}/{}) -> "
                        "survey-complete not fired again",
                        who, planetId, before.scanned, before.total);
            return SurveyNotify::kSkippedAlreadyComplete;
        }
        struct Ctx
        {
            std::uint32_t planetId;
            float         prevPct;
            std::uint8_t  reason;
            std::uint8_t  alreadyComplete;
            std::uint16_t pad {};
        } ctx {planetId, before.percent * kSurveyPercentScale, 0, 0, 0};
        SurveyCheckNotify(&ctx);
        if (spdlog::should_log(level))
        {
            const auto after = ReadSurveyTotals(planetId);
            spdlog::log(level, "SurveyCheck[{}]: planet 0x{:08X} {}/{} ({:.1f}%) -> {}/{} ({:.1f}%) => {}", who,
                        planetId, before.scanned, before.total, before.percent * 100.0f, after.scanned, after.total,
                        after.percent * 100.0f,
                        !after.ok          ? "totals unreadable after the check"
                        : after.Complete() ? "survey-complete event FIRED (first time at 100%)"
                                           : "not complete yet, no event");
        }
        return SurveyNotify::kCalled;
    }

    // Write a planet's ref-free survey STATE: the attribute "known" bits (magneto-
    // sphere / resources / atmosphere / gravity / temperature / water) + every
    // species & resource scan flag the engine tracks. This is the player-independent
    // core of "complete a planet" — no refs, no spawn. It does NOT fire the
    // completion event; callers choose when (MarkResourcesForPlanet / FinalizeSweptPlanet
    // / SweepBarrenChunk gate NotifySurveyProgress on the not-complete → complete
    // transition so Planets Fully Surveyed is not inflated). Returns forms marked.
    int WritePlanetSurveyState(std::uint32_t planetId, std::uint8_t delta = kDefaultScanDelta, bool includeSpecies = true)
    {
        SetPlanetAttributeBits(planetId);
        return MarkEverythingForPlanet(planetId, delta, includeSpecies);
    }

    // Mark a planet's canonical flora/fauna (authored in Starfield.esm's PNDT PPBD data,
    // see EsmReader) as scanned. This is the ONE thing the runtime can't give us for a
    // never-visited planet — the engine materialises its biome species only on landing —
    // so we read them from the ESM and pre-write their scan flags. When the player later
    // lands, those species spawn already-scanned (green) and the survey reads a true 100%.
    // planetId == the planet's FormID == the key in the ESM map. Returns species marked.
    //
    // Species "kind" filter for the green path (Papyrus passes the same ints; ToSpeciesKind
    // maps unknown values to Both so a typo never greys out every species).
    enum class SpeciesKind : std::int32_t
    {
        Both  = 0,  // flora + fauna
        Flora = 1,  // FLOR forms only
        Fauna = 2,  // NPC_ forms only
    };

    constexpr SpeciesKind ToSpeciesKind(std::int32_t kind) noexcept
    {
        switch (kind)
        {
        case 1:
            return SpeciesKind::Flora;
        case 2:
            return SpeciesKind::Fauna;
        default:
            return SpeciesKind::Both;
        }
    }

    inline bool SpeciesMatchesKind(std::uint32_t speciesFormId, SpeciesKind kind)
    {
        if (kind == SpeciesKind::Both)
            return true;
        auto* const form = RE::TESForm::LookupByID(speciesFormId);
        if (!form)
            return false;
        const auto ft = form->GetFormType();
        if (kind == SpeciesKind::Flora)
            return ft == RE::FormType::kFLOR;
        if (kind == SpeciesKind::Fauna)
            return ft == RE::FormType::kNPC_;
        return true;
    }

    // Increment a "Miscellaneous Statistics" counter (Data-menu Statistics list) by delta.
    // Table layout: RE::MiscStat (CommonLibSF). Bounded scan + in-place int add.
    void IncrementMiscStat(std::uintptr_t internedName, int delta)
    {
        if (delta == 0 || internedName == 0)
            return;
        const auto* enabled = MiscStatTrackingEnabled.get();
        if (!enabled || *enabled == 0)  // respect the engine's own "stats enabled" gate
            return;
        const auto* countPtr = MiscStatEntryCount.get();
        const auto* basePtr  = MiscStatTableBase.get();
        if (!countPtr || !basePtr)
            return;
        const std::uint32_t  count = *countPtr;
        const std::uintptr_t base  = *basePtr;
        if (base == 0 || count == 0 || count > 0x10000)  // sane upper bound on the table
            return;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            const auto entry = base + static_cast<std::uintptr_t>(i) * RE::MiscStatManager::kEntryStride;
            if (*reinterpret_cast<std::uintptr_t*>(entry + RE::MiscStatManager::kEntryNameOffset) == internedName)
            {
                *reinterpret_cast<std::int32_t*>(entry + RE::MiscStatManager::kEntryValueOffset) += delta;
                return;  // stat names are unique in the table
            }
        }
    }

    // True if `key`'s species slot on this planet's knowledge subobj is FULLY scanned (count != 0 and
    // percent at 100). A partly scanned species (one or two hand scans) is NOT fully scanned.
    bool IsSpeciesFullyScanned(void* subobj, std::uint32_t key)
    {
        return ReadSpeciesSlotState(subobj, key).Durable();
    }

    // True if this planet is ALREADY fully marked complete BY US: its attribute "known" bits are all
    // set AND every authored species is fully scanned. This mirrors the exact state our completion
    // writes, so it's the idempotency signal for the survey-COMPLETE event. We must NOT re-fire that
    // event for a planet we already completed: the engine's "Planets Fully Surveyed" statistic is NOT
    // deduped — every complete-event fire increments it — so re-running a completion would inflate it
    // without bound (observed 1780 -> 3746). A barren body has no species, so this reduces to the
    // attribute-bit check. Pure reads, all guarded (bounded by the planet's authored species list).
    bool IsPlanetFullyMarked(std::uint32_t planetId)
    {
        const auto db     = GetKnowledgeDB();
        const auto subobj = db ? ResolvePlanetSubobj(db, planetId) : nullptr;
        if (!subobj)
            return false;  // no entry -> never completed
        if ((*reinterpret_cast<std::uint32_t*>(subobj) & kSpeciesSlotAttrKnownBits) != kSpeciesSlotAttrKnownBits)
            return false;  // attribute "known" bits not fully set -> not complete
        const auto& m  = Esm::GetPlanetSpecies();
        const auto  it = m.find(planetId);
        if (it != m.end())
        {
            for (const auto sf : it->second)
            {
                std::uint32_t key = CanonicalFormId(RE::TESForm::LookupByID(sf));
                if (key == 0)
                    key = sf;
                if (!IsSpeciesFullyScanned(subobj, key))
                    return false;  // a species not fully scanned -> not complete
            }
        }
        return true;
    }

    // The player's ranks in the perks the HandScanner catalogs gate markers on (Skill_Botany /
    // Skill_Zoology in vanilla, read from the catalogs so DLC/Creation edits are picked up). A real
    // scan evaluates those HasPerk conditions against PlayerRef live; this is the same test (ID_101224
    // -> PerkRankData, rank byte != 0, exactly Papyrus HasPerk). Returns the runtime FormIDs the
    // player holds at rank >= 1. Fail-closed: any fault -> the perk counts as NOT held.
    std::vector<std::uint32_t> GetPlayerGatingPerks()
    {
        std::vector<std::uint32_t> held;
        auto** const playerSlot = PlayerSingleton.get();
        void* const  player     = playerSlot ? *playerSlot : nullptr;
        if (!player)
            return held;
        for (const auto perkId : Esm::GetCatalogGatingPerks())
        {
            auto* const perk = RE::TESForm::LookupByID(perkId);
            if (!perk || perk->GetFormType() != RE::FormType::kPERK)
                continue;
            try
            {
                const auto rankData = reinterpret_cast<std::uintptr_t>(FindPerkRank(player, perk));
                if (rankData != 0 && *reinterpret_cast<const std::uint8_t*>(rankData + kPerkRankDataRankOff) != 0)
                    held.push_back(perkId);
            }
            catch (...)
            {
                spdlog::warn("GetPlayerGatingPerks: perk 0x{:08X} lookup faulted -> treated as not held", perkId);
            }
        }
        return held;
    }

    // Fire the game's own ObjectScannedEvent for one species that became fully scanned now — what a
    // real scan's ID_52157 does on completion. Its MiscStats sink (ID_100393) owns the Statistics:
    //   FLOR & pct >= 100 -> Flora Fully Scanned;  NPC_ & pct >= 100 -> Fauna Fully Scanned;
    //   NPC_ & newly != 0 -> Unique Creatures Scanned (any pct; no dedupe in the sink).
    // so we do NOT write them ourselves (no double count). `firstScan` = the species had never been
    // scanned before (count byte was 0): pass newly = 1, as the engine does (newly = prevCount == 0).
    // A species the player had already partly scanned got its newly = 1 event from that first real
    // scan, so it is finished with newly = 0 — Fully Scanned counts, Unique Creatures does not repeat.
    // No live ref exists for a ref-free green, so ref = null -> the null handle, which the other two
    // sinks ignore; the event never reaches Papyrus (see fn_fire_object_scanned_t). Returns false if the
    // call faulted; the caller then falls back to the direct counter write so stats still land.
    bool FireObjectScannedEvent(std::uint32_t planetId, std::uint32_t speciesFormId, bool firstScan)
    {
        try
        {
            FireObjectScanned(planetId, 0, nullptr, speciesFormId, kScanPercentComplete, firstScan ? 1 : 0);
            return true;
        }
        catch (...)
        {
            spdlog::warn("FireObjectScannedEvent: planet 0x{:08X} species 0x{:08X} faulted", planetId, speciesFormId);
            return false;
        }
    }

    // Award the vanilla species scan-complete XP `count` times in one call: ID_101322(PlayerRef,
    // fScanComplete XP (ID_909785) * count, reason 0xD "Scan", applyPerkMult = true, src = null).
    // A real scan awards it per species on the not-complete -> complete transition for a creature, or
    // a plant carrying FloraTypeOrganic; the caller counts exactly those. Guarded; a fault awards nothing.
    void AwardScanXP(int count)
    {
        if (count <= 0)
            return;
        const auto* reward     = ScanCompleteXPReward.get();
        auto** const playerSlot = PlayerSingleton.get();
        void* const  player     = playerSlot ? *playerSlot : nullptr;
        if (!reward || !player)
            return;
        const float per = *reward;
        if (!(per > 0.0f) || per > kMaxScanXPPerSpecies)  // NaN / nonsense guard
            return;
        try
        {
            AwardXP(player, per * static_cast<float>(count), kXPReasonScan, true, nullptr, nullptr, nullptr);
            spdlog::debug("AwardScanXP: {} species x {} XP", count, per);
        }
        catch (...)
        {
            spdlog::warn("AwardScanXP: AwardXP faulted ({} species)", count);
        }
    }

    // Runtime FormID of the FloraTypeOrganic keyword (DO global ID_894885), 0 if unbound.
    std::uint32_t FloraTypeOrganicKeywordId()
    {
        auto** const slot = FloraTypeOrganicKeyword.get();
        const auto*  kw   = slot ? *slot : nullptr;
        return kw ? kw->GetFormID() : 0;
    }

    int MarkEsmSpeciesForPlanet(std::uint32_t planetId, SpeciesKind kind = SpeciesKind::Both)
    {
        const auto& m  = Esm::GetPlanetSpecies();
        const auto  it = m.find(planetId);
        if (it == m.end())
            return 0;  // barren / resource-only body — no authored flora/fauna

        // Real-scan side effects fire ONLY for species that transition to fully-scanned now (like a
        // natural scan's prev < required <= new), so repeated completions never re-fire the event,
        // re-award XP or double-count. Resolve the knowledge subobj ONCE (issue #9) for both the
        // pre-write slot-state reads and the MarkSpeciesScannedForPlanet writes below.
        std::uint8_t* const subobj = [&]() -> std::uint8_t* {
            const auto db = GetKnowledgeDB();
            return db ? ResolvePlanetSubobj(db, planetId) : nullptr;
        }();
        const std::uint32_t organicKw = FloraTypeOrganicKeywordId();

        int marked = 0, floraNew = 0, faunaNew = 0, partial = 0, already = 0, toppedUp = 0, xpCount = 0;
        int floraFallback = 0, faunaFallback = 0, uniqueFallback = 0;
        for (const auto speciesFormId : it->second)
        {
            if (!SpeciesMatchesKind(speciesFormId, kind))
                continue;  // kind filter: flora-only / fauna-only
            // The GREEN outline reads +0x21 keyed by the species' CANONICAL id (ID_83006-derived),
            // NOT the raw ESM form id. Writing the raw id completes the survey % (authored-array
            // walk) but leaves the outline blue. Write under the canonical so the outline lights
            // up too. Fall back to the raw id when the form has no resolvable canonical.
            std::uint32_t key = CanonicalFormId(RE::TESForm::LookupByID(speciesFormId));
            if (key == 0)
                key = speciesFormId;
            // Slot state BEFORE the write decides the side effects (M3):
            //   already fully scanned -> nothing at all (no write, no event, no XP);
            //   never scanned         -> write + event(newly=1) + XP;
            //   partly scanned by hand-> write + event(newly=0) + XP (vanilla awards the XP when the
            //                            count crosses the required count, whatever it was before).
            //   complete, low count   -> scanned while an older version lowered the requirement: top the
            //                            count up so it is complete under the real requirement. The game
            //                            already sent the event / XP / Statistics for it -> silent.
            const auto before = ReadSpeciesSlotState(subobj, key);
            if (before.Durable())
            {
                ++marked;   // still "a species in the complete state" for the caller's count
                ++already;
                continue;
            }
            if (before.NeedsTopUp())
            {
                if (TopUpSpeciesSlot(subobj, key, before))
                {
                    ++marked;
                    ++toppedUp;
                    spdlog::debug("MarkEsmSpeciesForPlanet: species 0x{:08X} key 0x{:08X} count {} pct {} -> count "
                                  "topped up to {} (was complete only under a lowered scan requirement; no "
                                  "event, no XP)",
                                  speciesFormId, key, before.count, before.percent, StrictScanCount());
                }
                continue;
            }
            if (MarkSpeciesScannedForPlanet(planetId, key, kDefaultScanDelta, subobj) == 1)
            {
                ++marked;
                auto* const f = RE::TESForm::LookupByID(speciesFormId);
                if (!f)
                    continue;
                const auto ft = f->GetFormType();
                if (ft != RE::FormType::kFLOR && ft != RE::FormType::kNPC_)
                    continue;
                const bool isFlora   = ft == RE::FormType::kFLOR;
                const bool firstScan = before.Untouched();
                (isFlora ? floraNew : faunaNew)++;
                if (!firstScan)
                    ++partial;
                spdlog::debug("MarkEsmSpeciesForPlanet: species 0x{:08X} key 0x{:08X} count {} pct {} -> complete "
                              "({}, event newly={})",
                              speciesFormId, key, before.count, before.percent,
                              firstScan ? "first scan" : "finished from a partial scan", firstScan ? 1 : 0);
                // The game's ObjectScannedEvent (-> Flora/Fauna Fully Scanned, Unique Creatures). Keyed
                // by the species' own form id, the id the event's sinks classify.
                if (!FireObjectScannedEvent(planetId, speciesFormId, firstScan))
                {
                    (isFlora ? floraFallback : faunaFallback)++;
                    if (!isFlora && firstScan)
                        ++uniqueFallback;
                }
                // Scan XP: every creature; a plant only when it carries FloraTypeOrganic (ID_52158's test).
                if (!isFlora || (organicKw != 0 && Esm::SpeciesHasKeyword(speciesFormId, organicKw)))
                    ++xpCount;
            }
        }

        AwardScanXP(xpCount);

        // Fallback ONLY for species whose event dispatch faulted: write the counters directly so the
        // Statistics still land (never for a species whose event fired — that would double count).
        // Mirrors the MiscStats sink: Unique Creatures only for a creature's FIRST scan.
        if (floraFallback)
        {
            if (const auto* name = MiscStatNameFloraFullyScanned.get())
                IncrementMiscStat(*name, floraFallback);
        }
        if (faunaFallback)
        {
            if (const auto* name = MiscStatNameFaunaFullyScanned.get())
                IncrementMiscStat(*name, faunaFallback);
        }
        if (uniqueFallback)
        {
            if (const auto* name = MiscStatNameUniqueCreatures.get())
                IncrementMiscStat(*name, uniqueFallback);
        }
        // One INFO line per planet that has species (life worlds only — a few hundred galaxy-wide):
        // the evidence for M3 (partial -> event + XP) and L1 (already complete -> no write).
        if (floraNew || faunaNew || already || toppedUp)
            spdlog::info("Species[planet 0x{:08X}]: {} flora + {} fauna completed now ({} first-scan event newly=1, "
                         "{} finished from a partial hand scan event newly=0), {} already complete (no write, no "
                         "event, no XP), {} scan count topped up (one-scan completion from an older version; no event, no "
                         "XP), {} XP awards, {} stat fallbacks",
                         planetId, floraNew, faunaNew, floraNew + faunaNew - partial, partial, already, toppedUp,
                         xpCount, floraFallback + faunaFallback);
        return marked;
    }

    // The engine's global form registry — a BSTScatterTable<FormID, TESForm*>.
    // ID_883341 is the global that holds the map pointer; it's what
    // TESForm::LookupByID (ID_47401) reads. Starfield does NOT keep planets in
    // TESDataHandler::formArrays (those are empty for galaxy types like PNDT), so
    // this registry is the only place to enumerate all planet forms. (AllFormsMap = ID_883341.)

    // Iterate every loaded form of a given type. Layout derived from the
    // LookupByID disassembly + CommonLibSF's BSTScatterTable iterator:
    //   map+0x10 -> entries base; map+0x18 -> slot count; slot stride 0x18;
    //   TESForm* at slot+0x08; nextIndex (int32) at slot+0x10, -1 == empty.
    // Defensive: bail (logging) on a null/absurd map rather than walking garbage.
    template <typename Fn>
    void ForEachFormOfType(RE::FormType type, Fn&& fn)
    {
        const auto map = *AllFormsMap.get();
        if (!map)
        {
            spdlog::warn("ForEachFormOfType: global form map is null");
            return;
        }
        const auto entries  = *reinterpret_cast<std::uintptr_t*>(map + 0x10);
        const auto capacity = *reinterpret_cast<std::uint64_t*>(map + 0x18);
        if (!entries || capacity == 0 || capacity > 8'000'000)
        {
            spdlog::warn("ForEachFormOfType: suspicious form map (entries=0x{:X} capacity={})", entries, capacity);
            return;
        }

        constexpr std::size_t kSlotStride = 0x18;
        constexpr std::size_t kValueOff   = 0x08;
        constexpr std::size_t kNextOff    = 0x10;
        for (std::uint64_t i = 0; i < capacity; ++i)
        {
            const auto slot = entries + i * kSlotStride;
            if (*reinterpret_cast<std::int32_t*>(slot + kNextOff) == -1)
                continue;  // empty slot
            auto* form = *reinterpret_cast<RE::TESForm**>(slot + kValueOff);
            if (form && form->GetFormType() == type)
                fn(form);
        }
    }

    // ---- Galaxy-wide "complete all survey data" -----------------------------
    //
    // Drive the engine's own ref-free scan-complete (ID_102650) for every planet.
    // One synchronous call per planet does the genuine completion an on-planet
    // scan would: sets the surveyed bit, creates the entry if missing, fires the
    // survey-complete event (the Survey Data slate reward), recurses over moons,
    // and updates the map UI. No spawn-and-scan, no teleport, no async two-phase,
    // no per-species/trait fiddling — the engine handles all of it.
    //
    // Cap is now just a runaway guard (well above the ~1798 real planet count);
    // the engine call (ID_102650) proved safe at scale, so we process them all.
    constexpr int kMaxScansPerRun = 5000;

    // Systemic-failure detector for the sweep's PER-PLANET fault isolation (issue #6): a single
    // faulting planet is caught, logged, skipped and queued as a straggler — it must NOT abort the
    // remaining ~1798 planets. But this many ATTEMPTED planets faulting IN A ROW is the signature
    // of a bad offset (every planet faults identically), so at the cap we abort THIS SWEEP only:
    // hard ERROR, remaining barren bodies counted as not-attempted (surfaced in the log AND the
    // player popup), and a re-run of the command stays viable. We deliberately do NOT latch
    // g_degraded here — that would no-op the very finalize/retry/report natives that surface the
    // failure (the popup would lie with failedCount=0) and make recovery-by-re-run impossible.
    // g_degraded stays reserved for uncaught faults that reach GuardedNative.
    constexpr int kMaxConsecutiveSweepFaults = 5;

    // Per-planet fault lines logged at ERROR before collapsing into one end-of-sweep summary line
    // that lists the remaining formIds (a galaxy run must not dump thousands of lines at release
    // level — but release level is INFO, so the lines must not be DEBUG either or they'd vanish).
    constexpr int kMaxPerPlanetFaultLines = 10;
    // FormIds listed explicitly in that summary line before truncating with "+K more".
    constexpr std::size_t kMaxFaultSummaryIds = 40;

    // Latched true when a bound native catches a fault (a C++ exception, or — because src/ is
    // built /EHa — an access violation), almost always a wrong/garbage offset deref. Once set,
    // the guarded natives short-circuit to safe defaults so the feature disables cleanly instead
    // of re-faulting on the same bad offset every call. Cleared only by a game restart.
    inline std::atomic<bool> g_degraded {false};

    // Form IDs of the planets the last sweep scan-completed. Consumed by the
    // Papyrus trait pass (Planet.GetKeywordTypeList(44) -> MarkTraitKnownForPlanet)
    // — the original mod's proven trait path, which ID_102650 alone doesn't apply
    // to every planet (it skips already-discovered ones).
    inline std::vector<std::uint32_t> g_sweepPlanetForms;
    // Form IDs of the sweep's STRAGGLERS: planets whose survey state could NOT be fully written
    // in-frame (the async ID_102650 entry create hadn't flushed, so the write no-op'd/partially
    // landed — or the per-planet body faulted). This is the EXACT set the Papyrus finalize/retry
    // passes must mop up; planets Phase 1 completed in-frame never appear here, so the mop-up no
    // longer restamps the whole sweep (the issue #6 perf win). FinalizeSweptPlanet REMOVES a
    // planet once its post-write state reads fully marked, so after the bounded retry passes the
    // residue is exactly the never-resolved failures (ReportSweepFailures logs + counts those).
    // Guarded by g_sweepMtx alongside the sweep list.
    inline std::vector<std::uint32_t> g_stragglerPlanetForms;
    // Barren PNDT form IDs collected by the cheap Phase 1 enumerate step (issue #9). The Papyrus
    // drive loop walks this list in chunks via SweepBarrenChunk — NOT the full ~1798 in one frame.
    // Guarded by g_sweepMtx with the other sweep vectors.
    inline std::vector<std::uint32_t> g_barrenWorkForms;
    inline std::mutex                 g_sweepMtx;

    // Planets the barren enumeration must leave out this run (review H2): the target planets of the
    // player's accepted mission-board survey missions. Papyrus clears and refills this at the start
    // of every barren run (ClearExcludedPlanets / ExcludePlanet). Runtime PNDT form ids; a handful at
    // most, so a vector + linear find. Own mutex: independent of the sweep's failure accounting.
    inline std::mutex                 g_excludedMtx;
    inline std::vector<std::uint32_t> g_excludedPlanetForms;
    constexpr std::size_t             kMaxExcludedPlanets = 256;  // bound: far above any real mission count
    // Barren planets the last sweep did NOT attempt because the consecutive-fault cap aborted it
    // (0 on a healthy run). They are in neither the straggler list nor the failure report — this
    // count is how the abort is surfaced to Papyrus (GetSweepNotAttemptedCount) so the popup can
    // say "sweep aborted early — N worlds not attempted" instead of under-reporting.
    inline std::atomic<int> g_sweepNotAttempted {0};

    // === Issue #13: re-entrant-invocation gate ===
    // g_sweepPlanetForms/g_stragglerPlanetForms/g_barrenWorkForms (above) and g_lifePlanetCache
    // (defined further below, alongside EnumerateLifePlanets) are native-side vectors CONSUMED BY
    // INDEX from Papyrus across MANY frames — the chunked barren sweep yields via Utility.Wait
    // between chunks, and both the barren finalize pass and the life-planet finalize pass yield
    // again. g_sweepMtx keeps each vector's own internal state consistent under concurrent access,
    // but it does NOT stop a second console invocation (or an auto-scan firing mid-run) from
    // CLEARING/REFILLING a vector out from under an active Papyrus loop that is still walking it by
    // index — that reads out-of-range or stale data, a race the mutex alone cannot prevent. Fix: a
    // single "a completion run is active" gate that every long-running/chunked entry point acquires
    // before touching these caches and releases on exit (TryBeginRun/EndRun below; Papyrus-side
    // wrappers in CompletePlanetSurveyQuest.psc).
    //
    // GENERATION TOKEN (PR #25 review — the ABA-steal race): a bare bool gate is unsafe to STEAL.
    // If TryBeginRun presumes a long-held gate abandoned and takes it, but the old run is actually
    // still ALIVE (realistic: the gate is acquired BEFORE CompleteBarrenPlanets' modal intro
    // Message.Show, so a player AFK on that popup for >= the timeout parks a healthy run on the gate
    // indefinitely), the old run's late EndRun would release the NEW owner's gate — and a third
    // invocation could then start and interleave with the new run on the shared index caches:
    // exactly the corruption this gate exists to prevent. Fix: every successful acquire/steal bumps
    // a monotonic GENERATION and returns it to the caller; EndRun(generation) only clears the gate
    // when the caller's generation matches the CURRENT one. A stolen run's late EndRun mismatches
    // (its generation was superseded) and becomes a logged no-op — a steal can never be undone by
    // its victim. This is also what makes acquiring before the modal intro acceptable: the worst
    // case for an AFK-held gate is a WARN-logged steal whose victim self-neutralizes on wake.
    //
    // All gate state below is guarded by g_runGateMtx (plain fields, not atomics): acquire, steal,
    // release, validate and the session-boundary clear each read+write several fields as one unit
    // (active/generation/startTicks/owner), and none of these calls is hot-path (a handful per run,
    // not per frame), so one small mutex is simpler and airtight versus juggling atomic orderings.
    inline std::mutex   g_runGateMtx;
    inline bool         g_runActive = false;   // a completion run currently holds the gate
    inline std::int32_t g_runGeneration = 0;   // monotonic; bumped on EVERY successful acquire/steal
    inline std::int64_t g_runStartTicks = 0;   // steady_clock ticks at the holder's acquire (steal aging)
    inline std::string  g_runOwner;            // holder's run name — reject/steal/mismatch diagnostics
    // Run names come from our own .psc call sites (short literals); bound the copy anyway
    // (crash-safety: never trust an unbounded string on a diagnostics path).
    constexpr std::size_t kMaxRunNameLen = 64;

    // STUCK-GATE FAILSAFE (issue #13): Papyrus has no try/finally, and — worse than a normal early
    // Return, which the *Core-function pattern already handles (control always returns to the gated
    // wrapper's next statement, so EndRun still runs) — it can die mid-run in ways that never
    // execute ANY more of its own code at all: an uncaught VM error, a save-load mid-run, or
    // quit-to-menu (the exact reason InstallSessionReRegisterPoller exists below — a session
    // teardown drops the formless script's VM state outright). If any of those happen while the
    // gate is held, a naive gate latches TRUE forever and bricks every completion command for the
    // rest of the process — "requires a game restart" is explicitly not acceptable here. Two
    // independent, deliberately-redundant failsafes:
    //   1) TIME-BASED THEFT (TryBeginRun, below): a gate held longer than kStuckRunTimeoutSec is
    //      presumed abandoned and stolen, with a WARN so a genuinely-stuck gate is still visible in
    //      the log even though it self-heals. The bound is deliberately generous (minutes, not
    //      seconds): a HEALTHY galaxy sweep can legitimately run for a couple of minutes (Phase 1
    //      alone is ~12 Wait(0.1) hops over ~1798 planets, plus up to 3 finalize Wait(1.0) passes on
    //      top) — a short timeout would steal a healthy run's gate mid-flight. The generation token
    //      above makes even a WRONG steal (victim still alive, e.g. AFK on the intro modal) safe:
    //      the victim's late EndRun mismatches and cannot free the new owner's gate, and its Core
    //      body refuses to proceed past its generation check (see IsRunActive + the fail-closed
    //      checks in the .psc Core functions).
    //   2) SESSION-BOUNDARY CLEAR (Engine::ResetPendingCompletionState, called on the Main-Menu-
    //      opened rising edge): a brand-new game session cannot possibly have a run in flight — the
    //      entire Papyrus VM state that would have been running one (including any in-progress
    //      CompleteBarrenPlanets loop) was just torn down — so clearing the gate there is always
    //      correct, and it fires immediately (no multi-minute wait) for the most common real-world
    //      stuck case: quit-to-menu mid-run.
    //
    // STEAL/CACHE-HYGIENE INVARIANT (PR #25 review): a steal (or any fresh acquire) never consumes a
    // previous run's stale cache indices, because EVERY gated run re-enumerates its work list at run
    // start, BEFORE consuming any index: the barren path's CompleteAllPlanetsSurveyData rebuilds
    // g_barrenWorkForms and resets g_sweepPlanetForms/g_stragglerPlanetForms/fault state; the life
    // path's EnumerateLifePlanets clears and refills g_lifePlanetCache; the CompletePlanet path
    // consumes no index cache at all (per-planet natives only). Any FUTURE gated flow must keep this
    // invariant: enumerate-first, then consume — never consume a list a previous run built.
    constexpr std::int64_t kStuckRunTimeoutSec = 300;  // 5 min — generous vs. a healthy multi-minute galaxy sweep

    // Cross-chunk Phase 1 accumulators (issue #9). The fault streak MUST span chunks — a systemic
    // bad-offset still trips the cap even when faults land in adjacent chunks. Papyrus drive is
    // single-threaded on the main thread; g_sweepMtx still guards vector merges.
    struct SweepPhase1Accum
    {
        int                                      completed         = 0;  // attempted AND succeeded
        int                                      markedTotal       = 0;
        int                                      firedInFrame      = 0;
        int                                      leftForFinalize   = 0;
        int                                      writeNoop         = 0;
        int                                      faulted           = 0;
        int                                      consecutiveFaults = 0;  // spans chunks
        int                                      skipped           = 0;  // over kMaxScansPerRun
        int                                      skippedLiving     = 0;
        int                                      totalPndt         = 0;
        int                                      chunkCount        = 0;
        bool                                     aborted           = false;
        bool                                     summaryLogged     = false;
        std::chrono::steady_clock::time_point    t0 {};
        std::vector<std::uint32_t>               faultedForms;
        // Finalize-pass timing (issue #9): wall ms spent inside FinalizeSweptPlanet across retries.
        std::int64_t                             finalizeMs    = 0;
        int                                      finalizeCalls = 0;
        bool                                     finalizeLogged = false;
    };
    inline SweepPhase1Accum g_phase1;

    // Emit the Phase 1 aggregate INFO line once (end of last chunk or abort). Call with g_sweepMtx held.
    void LogPhase1SummaryLocked()
    {
        if (g_phase1.summaryLogged)
            return;
        g_phase1.summaryLogged = true;

        // Collapse the per-planet fault lines beyond the cap into one bounded summary.
        if (g_phase1.faultedForms.size() > static_cast<std::size_t>(kMaxPerPlanetFaultLines))
        {
            std::string ids;
            const auto  begin = static_cast<std::size_t>(kMaxPerPlanetFaultLines);
            const auto  end   = std::min(g_phase1.faultedForms.size(), begin + kMaxFaultSummaryIds);
            for (std::size_t k = begin; k < end; ++k)
                ids += std::format("{}0x{:08X}", k == begin ? "" : ", ", g_phase1.faultedForms[k]);
            if (end < g_phase1.faultedForms.size())
                ids += std::format(", +{} more", g_phase1.faultedForms.size() - end);
            spdlog::error("CompleteAllPlanetsSurveyData: ...and {} more faulted planets: formIds=[{}]",
                          g_phase1.faultedForms.size() - begin, ids);
        }
        const int notAttempted = g_sweepNotAttempted.load(std::memory_order_relaxed);
        if (g_phase1.aborted)
            spdlog::error("CompleteAllPlanetsSurveyData: sweep ABORTED after {} faults; {} barren planets not attempted — re-run the command to retry them",
                          g_phase1.faulted, notAttempted);

        const auto phase1Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - g_phase1.t0)
                                  .count();
        spdlog::info("CompleteAllPlanetsSurveyData: Phase 1 swept {} PNDT forms, {} attempted+succeeded ({} fired in-frame, {} left for finalize, {} write no-op), {} living skipped (flora/fauna left for on-planet), {} resource/attribute flags set, {} per-planet faults, {} not attempted{}, {} over cap — {} chunks, {} ms total",
                     g_phase1.totalPndt, g_phase1.completed, g_phase1.firedInFrame, g_phase1.leftForFinalize,
                     g_phase1.writeNoop, g_phase1.skippedLiving, g_phase1.markedTotal, g_phase1.faulted,
                     notAttempted, g_phase1.aborted ? " (SWEEP ABORTED: consecutive-fault cap)" : "",
                     g_phase1.skipped, g_phase1.chunkCount, phase1Ms);
    }

    // Shared barren classification (issue #16): every PNDT form with a readable planet id and NO
    // authored flora/fauna, as one formId list. Used by BOTH the resources sweep's Phase 1 enumerate
    // (EnumerateBarrenPlanetsForSweep, below) and the standalone Papyrus EnumerateBarrenPlanets
    // native (the decoupled traits-only pass), so the two sets can never drift apart.
    //
    // Enumerates from the global form registry — TESDataHandler::formArrays[kPNDT] is empty in
    // Starfield (galaxy forms live in the registry / galaxy DB, not the per-type arrays). The ESM
    // species map is parsed up front (cached): a planet that HAS authored flora/fauna is skipped —
    // barren-sweep resource writes on it would mark its flora/fauna "scanned" ref-free via the
    // aggregator (an invalid half-state); living worlds get the dedicated life path instead.
    std::vector<std::uint32_t> CollectBarrenPlanetForms(int& total, int& skippedLiving)
    {
        std::vector<std::uint32_t> work;
        total         = 0;
        skippedLiving = 0;
        int faulted   = 0;

        const auto& planetSpecies = Esm::GetPlanetSpecies();
        // FAIL CLOSED (review M6): "barren" is decided by ABSENCE from the species map, so a map that
        // failed to load would class every living world as barren and the sweep would half-complete
        // it (species flagged with no markers / XP / events) — permanently, in the save. With no usable
        // map there is no safe barren list at all; with a partly failed load order, planets that
        // belong to a plugin we could not read have unknown life status and are left out.
        const auto health = Esm::GetParseHealth();
        if (!health.Usable())
        {
            spdlog::error("CollectBarrenPlanetForms: galaxy data unusable (parse completed={}, {} life planets, "
                          "{}/{} plugin files read, base master {}) — barren list left EMPTY so no world is "
                          "mis-classified; see the EsmReader lines above",
                          health.completed, health.planets, health.sourcesParsed, health.sourcesTotal,
                          health.baseFailed ? "FAILED" : "ok");
            return work;
        }
        int skippedUnknown  = 0;
        int skippedExcluded = 0;
        std::vector<std::uint32_t> excluded;
        {
            std::lock_guard lock(g_excludedMtx);
            excluded = g_excludedPlanetForms;  // snapshot: the lambda below must not hold our mutex
        }
        ForEachFormOfType(RE::FormType::kPNDT, [&](RE::TESForm* form)
        {
            ++total;
            // PER-FORM fault isolation (PR #26 review; same spirit as SweepBarrenChunk's per-planet
            // catch): one bad PNDT — a garbage +0x54 read on a malformed form — must skip just that
            // form. Without this, a single AV escapes to GuardedNative, latches the session-wide
            // degrade and kills every later traits/system native over one form. /EHa (src is built
            // with it) makes catch(...) trap the access violation, not just C++ exceptions.
            try
            {
                if (!form)
                    return;
                const auto planetId = ReadPlanetId(form);
                if (!planetId)
                    return;
                if (planetSpecies.count(planetId))
                {
                    ++skippedLiving;
                    return;
                }
                if (health.sourcesFailed != 0 && Esm::IsFromFailedSource(form->GetFormID()))
                {
                    ++skippedUnknown;  // its plugin could not be read -> life status unknown -> leave alone
                    return;
                }
                if (!excluded.empty() &&
                    std::find(excluded.begin(), excluded.end(), form->GetFormID()) != excluded.end())
                {
                    ++skippedExcluded;  // accepted survey-mission target (H2) -> the player finishes it on the planet
                    spdlog::info("CollectBarrenPlanetForms: planet form 0x{:08X} left out — target of an accepted "
                                 "survey mission",
                                 form->GetFormID());
                    return;
                }
                work.push_back(form->GetFormID());
            }
            catch (...)
            {
                ++faulted;
            }
        });
        if (health.sourcesFailed != 0)
            spdlog::warn("CollectBarrenPlanetForms: {} of {} plugin files could not be read; {} planets from those "
                         "plugins left OUT of the barren list (life status unknown)",
                         health.sourcesFailed, health.sourcesTotal, skippedUnknown);
        if (skippedExcluded > 0)
            spdlog::info("CollectBarrenPlanetForms: {} accepted survey-mission target planet(s) left out of the "
                         "barren list",
                         skippedExcluded);
        if (faulted > 0)
            spdlog::warn("CollectBarrenPlanetForms: {} PNDT forms faulted during classification and were skipped", faulted);
        return work;
    }

    // Cheap Phase 1 enumerate (issue #9): collect every barren PNDT formId into g_barrenWorkForms,
    // reset sweep/straggler/fault state, start the Phase 1 timer. Does NOT discover/write any planet
    // — that is SweepBarrenChunk's job across frames. Returns the barren work-list size.
    int EnumerateBarrenPlanetsForSweep()
    {
        const auto t0            = std::chrono::steady_clock::now();
        int        total         = 0;
        int        skippedLiving = 0;
        auto       work          = CollectBarrenPlanetForms(total, skippedLiving);

        const int workCount = static_cast<int>(work.size());
        {
            std::lock_guard lock(g_sweepMtx);
            g_barrenWorkForms      = std::move(work);
            g_sweepPlanetForms     = {};
            g_stragglerPlanetForms = {};
            g_phase1               = SweepPhase1Accum {};
            g_phase1.t0            = t0;
            g_phase1.totalPndt     = total;
            g_phase1.skippedLiving = skippedLiving;
            // Empty work list: log the Phase 1 end summary immediately (no chunks will run).
            if (workCount == 0)
                LogPhase1SummaryLocked();
        }
        g_sweepNotAttempted.store(0, std::memory_order_release);

        spdlog::info("CompleteAllPlanetsSurveyData: Phase 1 enumerate: {} barren of {} PNDT ({} living skipped) — work will be chunked across frames",
                     workCount, total, skippedLiving);
        return workCount;
    }

    // Process one chunk of the barren work list (issue #9). Per-planet semantics are EXACTLY the
    // former monolithic Phase 1 body: pre-write guard → discover → write → post-check → conditional
    // event → straggler/fault/notAttempted accounting, with /EHa per-planet fault isolation.
    //
    // Returns:
    //   >= 0  work-list slots advanced this call (Papyrus: startIndex += ret). 0 = nothing left /
    //         empty range / already finished.
    //   -1    consecutive-fault cap aborted the sweep; remaining barren bodies are counted as
    //         notAttempted. Papyrus must break its chunk loop (do not keep calling).
    //
    // Fault-streak semantics: g_phase1.consecutiveFaults is NOT reset between chunks — only a
    // successful attempt (or already-complete clean predicate read) clears it. Abort mid-chunks
    // freezes further writes; remaining work-list entries become notAttempted; Phase 1 summary logs.
    int SweepBarrenChunk(int startIndex, int count, bool writeState)
    {
        if (startIndex < 0 || count <= 0)
            return 0;

        // Local accumulators merged under the lock at the end (and on abort) so engine calls never
        // hold g_sweepMtx. consecutiveFaults / completed / aborted are snapshotted then written back.
        std::vector<std::uint32_t> chunkFids;
        int                        completedBase     = 0;
        int                        faultedBase       = 0;  // so per-planet ERROR numbering stays sweep-global
        int                        consecutiveFaults = 0;
        int                        completed         = 0;
        int                        markedTotal       = 0;
        int                        firedInFrame      = 0;
        int                        leftForFinalize   = 0;
        int                        writeNoop         = 0;
        int                        faulted           = 0;
        int                        skipped           = 0;
        bool                       aborted           = false;
        std::vector<std::uint32_t> sweptForms;
        std::vector<std::uint32_t> stragglerForms;
        std::vector<std::uint32_t> faultedForms;
        {
            std::lock_guard lock(g_sweepMtx);
            if (g_phase1.aborted)
                return -1;
            const int workSize = static_cast<int>(g_barrenWorkForms.size());
            if (startIndex >= workSize)
            {
                LogPhase1SummaryLocked();
                return 0;
            }
            const int end = (std::min)(startIndex + count, workSize);
            chunkFids.assign(g_barrenWorkForms.begin() + startIndex,
                             g_barrenWorkForms.begin() + end);
            ++g_phase1.chunkCount;
            completedBase     = g_phase1.completed;
            consecutiveFaults = g_phase1.consecutiveFaults;
            faultedBase       = g_phase1.faulted;
        }

        const int chunkLen = static_cast<int>(chunkFids.size());
        int       advanced = 0;

        for (int ci = 0; ci < chunkLen; ++ci)
        {
            if (aborted)
                break;
            if (completedBase + completed >= kMaxScansPerRun)
            {
                ++skipped;
                ++advanced;
                continue;
            }

            const auto fid = chunkFids[static_cast<std::size_t>(ci)];
            auto*      form = RE::TESForm::LookupByID(fid);
            const auto planetId = ReadPlanetId(form);
            if (!form || !planetId)
            {
                // Unresolvable form mid-sweep: treat as a soft skip (not a fault streak — no engine
                // offset touch). Still advance the cursor so the list cannot stall.
                ++advanced;
                continue;
            }

            // PER-PLANET fault isolation (issue #6): one faulting planet must not abort the rest of
            // the sweep, and must never latch the global degraded flag on its own (GuardedNative
            // wraps the WHOLE native, so before this a single bad form killed every remaining planet
            // AND every later native this session). A caught fault skips just that planet and queues
            // it as a straggler — the Papyrus finalize/retry passes get another (fault-isolated) shot
            // and report it if it never resolves. Only kMaxConsecutiveSweepFaults ATTEMPTS faulting in
            // a row — the systemic bad-offset signature — abort the sweep (sweep-local; NOT g_degraded,
            // see the constant's comment). The streak SPANS chunks (issue #9).
            try
            {
                // writeState=false (the traits-only path): just RECORD the barren world — do NOT discover or
                // write resources. The Papyrus traits pass marks trait-known (self-sufficient; needs no entry),
                // so "traits" never writes a single resource flag.
                if (writeState)
                {
                    // Idempotency guard (unchanged): skip any planet already fully completed on a PRIOR run,
                    // so we never re-fire the completion event (the engine's "Planets Fully Surveyed" stat is
                    // NOT deduped — every fire increments it). Evaluated ONCE here on the PRE-write state, so
                    // writing the state below does NOT make the guard see this planet as "already complete":
                    // a planet that passes the guard ALWAYS reaches step 3's fire decision. This successful
                    // engine read also ends any fault streak — the streak measures consecutive FAILING
                    // engine access, and this planet's predicate just evaluated cleanly.
                    if (IsPlanetFullyMarked(planetId))
                    {
                        consecutiveFaults = 0;
                        ++advanced;
                        continue;
                    }
                    // ORDERING GUARANTEE (issue #8): the completion event fires LAST, only after this planet's
                    // survey state is fully written. Discover/create must still come FIRST (the writes need the
                    // entry to exist), so an abort between steps 1 and 3 can leave a planet discovered-but-
                    // partially-written — that partial state is exactly what the Papyrus FinalizeSweptPlanet
                    // pass (and any re-run: the guard above sees it as incomplete) mops up. What can NOT happen
                    // any more is "completion event fired / slate dropped but data unwritten".
                    //  1) ScanCompletePlanet (ID_102650) CREATES the per-planet knowledge entry (ID_52204).
                    //     REQUIRED first: ResolvePlanetSubobj is a pure lookup, so the writes at step 2 silently
                    //     no-op until the entry exists. Its internal survey-notify (ID_97853) fires here at the
                    //     PRE-write ~0% survey, so it does NOT complete/reward. The create and that internal
                    //     notify are welded inside one opaque engine call and cannot be separated (decompile:
                    //     re/ghidra/output/scan-complete.txt, ID_102651 — ID_52204 @ +0x108, ID_97853 @ +0x241).
                    // The engine's own totals BEFORE any write — handed to the survey check at step 3
                    // (review M1/M2: the engine's numbers, not our bookkeeping, decide a re-fire).
                    const auto before = ReadSurveyTotals(planetId);
                    if (before.Complete())
                    {
                        // Fully surveyed by the GAME's own count (e.g. finished by hand) even though our
                        // attribute-bit record says otherwise: leave it alone. Running the discover below
                        // would send survey-complete again through its internal check (review M2).
                        spdlog::info("SweepBarrenChunk: planet 0x{:08X} already at 100% by the game's own totals "
                                     "({}/{}) -> left alone, survey-complete not fired again",
                                     planetId, before.scanned, before.total);
                        consecutiveFaults = 0;
                        ++advanced;
                        continue;
                    }
                    ScanCompletePlanet(0, planetId, 1);
                    //  2) WRITE the ref-free survey state (attribute bits + resource scan flags) BEFORE the
                    //     completion event. With no flora/fauna on these bodies this reaches a genuine 100%.
                    const int written = WritePlanetSurveyState(planetId, kDefaultScanDelta);
                    markedTotal += written;
                    //  3) FIRE the completion event LAST — and ONLY if the write actually landed in full
                    //     (post-write re-check). When the entry create was async and step 2 no-op'd, firing
                    //     ID_97853 on a <100% planet would be pointless engine-call volume at galaxy scale, so
                    //     the planet is RECORDED as a straggler (the exact set, not just a count — issue #6)
                    //     for the Papyrus FinalizeSweptPlanet retry passes, which complete it a beat later
                    //     once the deferred create has flushed.
                    if (IsPlanetFullyMarked(planetId))
                    {
                        if (NotifySurveyProgress(planetId, before, "BarrenSweep", /*quiet=*/true) ==
                            SurveyNotify::kCalled)
                            ++firedInFrame;
                    }
                    else
                    {
                        ++leftForFinalize;
                        stragglerForms.push_back(fid);
                        if (written == 0)
                            ++writeNoop;
                    }
                }
                sweptForms.push_back(fid);
                ++completed;
                consecutiveFaults = 0;
                ++advanced;
            }
            catch (...)
            {
                ++faulted;
                ++consecutiveFaults;
                // Degrade-and-continue: queue the planet as BOTH swept (the trait pass still covers
                // it) and straggler (the finalize retry re-attempts the write — fault-isolated there
                // too — and ReportSweepFailures names it if it never lands). Log volume is bounded:
                // the first kMaxPerPlanetFaultLines fault at ERROR, the rest collapse into ONE
                // summary ERROR after the sweep (release level is INFO, so DEBUG would hide them).
                stragglerForms.push_back(fid);
                sweptForms.push_back(fid);
                faultedForms.push_back(fid);
                const int faultNum = faultedBase + faulted;
                if (faultNum <= kMaxPerPlanetFaultLines)
                    spdlog::error("CompleteAllPlanetsSurveyData: caught fault completing planetId=0x{:08X} — planet skipped, queued as straggler (fault #{} this sweep)",
                                  planetId, faultNum);
                ++advanced;
                if (consecutiveFaults >= kMaxConsecutiveSweepFaults)
                {
                    aborted = true;
                    spdlog::error("CompleteAllPlanetsSurveyData: {} consecutive per-planet faults — systemic failure (bad offset?); aborting THIS sweep (mod stays active; re-run the command to retry)",
                                  consecutiveFaults);
                }
            }
        }

        // Merge chunk results into global sweep state. On abort, every work-list entry AFTER the
        // last advanced index becomes notAttempted (including later chunks never started).
        int notAttemptedAdd = 0;
        {
            std::lock_guard lock(g_sweepMtx);
            g_sweepPlanetForms.insert(g_sweepPlanetForms.end(), sweptForms.begin(), sweptForms.end());
            g_stragglerPlanetForms.insert(g_stragglerPlanetForms.end(), stragglerForms.begin(), stragglerForms.end());
            g_phase1.completed += completed;
            g_phase1.markedTotal += markedTotal;
            g_phase1.firedInFrame += firedInFrame;
            g_phase1.leftForFinalize += leftForFinalize;
            g_phase1.writeNoop += writeNoop;
            g_phase1.faulted += faulted;
            g_phase1.consecutiveFaults = consecutiveFaults;
            g_phase1.skipped += skipped;
            g_phase1.faultedForms.insert(g_phase1.faultedForms.end(), faultedForms.begin(), faultedForms.end());

            if (aborted)
            {
                g_phase1.aborted = true;
                // startIndex + advanced is the first NOT-yet-consumed index; everything from there
                // to the end of the work list was never attempted.
                const int firstNotAttempted = startIndex + advanced;
                const int ws                = static_cast<int>(g_barrenWorkForms.size());
                if (firstNotAttempted < ws)
                    notAttemptedAdd = ws - firstNotAttempted;
                g_sweepNotAttempted.store(notAttemptedAdd, std::memory_order_release);
                LogPhase1SummaryLocked();
            }
            else if (startIndex + advanced >= static_cast<int>(g_barrenWorkForms.size()))
            {
                LogPhase1SummaryLocked();
            }
            else
            {
                spdlog::debug("SweepBarrenChunk: advanced {} (start={} count={}) completed+={} faults+={} streak={}",
                              advanced, startIndex, count, completed, faulted, consecutiveFaults);
            }
        }

        if (aborted)
            return -1;
        return advanced;
    }

    // Attempted+succeeded count from the last (possibly still-running) Phase 1 — for Papyrus logs
    // that previously used CompleteAllPlanetsSurveyData's return value as "scanned".
    int GetSweepCompletedCount()
    {
        std::lock_guard lock(g_sweepMtx);
        return g_phase1.completed;
    }

    // Pending CompleteSurvey dispatch. Set by the scan hook via Papyrus's
    // CompleteSurveyIfEnabled; consumed by the poller when scanner UI is closed.
    // Deferring CompleteSurvey out of the active-scanner state avoids a race
    // between PlaceAtMe and the scanner UI's ref-list rendering.
    inline std::atomic<bool> g_pendingCompleteSurvey {false};

    // Hand Scanner toggle "known off" back-off (review L3). The scan hook fires on EVERY scan tick and
    // used to dispatch a Papyrus call each time just to read the toggle (and, with the mod's ESM
    // disabled, log an error each time). Papyrus now reports "toggle is off / unresolved" here and
    // the hook skips dispatching until this steady_clock time (ms). Deliberately a short TTL, not a
    // cache: a stale "off" can only suppress auto-complete for kToggleOffBackoffMs, and the session
    // poller clears it at once when the Pause/Settings menu or a loading screen closes — the only
    // places the toggle can change.
    inline std::atomic<std::int64_t> g_handToggleOffUntilMs {0};
    constexpr std::int64_t           kToggleOffBackoffMs = 10'000;

    inline std::int64_t SteadyNowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    // Countdowns owned by the poller (main-thread-only writes). Grace periods
    // from flag-set to actually running the dispatch, so the scanner UI has time
    // to dismiss and its rendering pipeline to quiesce.
    inline int g_completeSurveyCountdown {0};

    // === Galaxy-map ("star map") scan → complete-that-planet ===
    // Set by the star-map scan hook (Hook::StarMapScanHook) when the player scans a body on the
    // galaxy map. g_galaxyScanPlanetFormId holds that body's PNDT FormID; g_pendingGalaxyScan
    // flags a dispatch. The poller picks it up and calls Papyrus _GalaxyMapScanComplete, which
    // reads the id via GetGalaxyScanPlanetFormId and completes that planet (if the toggle is on).
    // Unlike the on-surface path this is fully ref-free (no PlaceAtMe), so it does NOT wait for a
    // menu to close — the star map updates live — just a short grace out of the hook's call frame.
    inline std::atomic<bool>          g_pendingGalaxyScan {false};
    inline std::atomic<std::uint32_t> g_galaxyScanPlanetFormId {0};
    inline int                        g_galaxyScanCountdown {0};

    // === StarMap info-panel repaint after a galaxy-map completion ===
    // The star map caches the selected-planet panel (SURVEY %/RESOURCES/TRAITS) when it repaints
    // right after the scan — which is BEFORE our ~0.5s-later completion — so it only re-reads on a
    // manual deselect/reselect. ID_93988 is the engine's own "repopulate that panel from the
    // knowledge DB" routine (StarMapMenu*). We capture the live StarMap menu pointer from the scan
    // handler's own ID_93988 call (StarMapRefreshCaptureHook) and re-invoke ID_93988 on it once our
    // completion has finished, so the panel repaints to 100% in place.
    //   g_starMapMenu        — the panel CONTROLLER (param_1 of ID_94011→ID_93988) seen at the last
    //                          natural refresh. NOT the IMenu — see RefreshStarMapPanelIfOpen.
    //   g_starMapPanelPlanet — the planet id (2nd arg of ID_93988) shown in that panel.
    //   g_pendingStarMapRefresh — set by _GalaxyMapScanComplete when done; poller repaints next frame.
    inline std::atomic<void*>         g_starMapMenu {nullptr};
    inline std::atomic<std::uint32_t> g_starMapPanelPlanet {0};
    inline std::atomic<bool>          g_pendingStarMapRefresh {false};

    // Clear all our process-global "pending" state. Called on the exit-to-menu boundary: these flags
    // and captured pointers are process-resident (they outlive a game session), so a scan captured
    // just before quitting to the Main Menu must NOT dispatch a completion into the NEXT game — that
    // would write a stale planet's survey state into the new session. Also drops the captured StarMap
    // menu pointer (a prior session's menu is freed). Countdowns are poller-owned and self-reset once
    // their flags are false. (Does NOT touch the engine's own knowledge DB — that's the game's to
    // reset; we only clear OUR queue.)
    //
    // Issue #13 stuck-gate failsafe #2 (see the g_runActive comment): also unconditionally clears
    // the re-entrancy gate here. A brand-new session cannot have a live completion run — the entire
    // Papyrus VM state that would have been running one was just torn down by the session boundary —
    // so this is always safe, and it is the FAST path for the most common real-world stuck-gate cause
    // (quit-to-menu mid-run): it fires the moment the Main Menu opens, no multi-minute timeout wait.
    // The generation is bumped too, so a late EndRun/IsRunActive from the dead run (should be
    // impossible after teardown — belt and braces) mismatches instead of touching the next session.
    inline void ResetPendingCompletionState()
    {
        {
            std::lock_guard lock(g_runGateMtx);
            if (g_runActive)
            {
                spdlog::warn("Session boundary (Main Menu): completion run '{}' (generation {}) still held the "
                             "gate — cleared (the prior session's Papyrus run was torn down mid-run, e.g. "
                             "quit-to-menu)",
                             g_runOwner, g_runGeneration);
                g_runActive = false;
                ++g_runGeneration;
                g_runOwner.clear();
            }
        }
        g_pendingCompleteSurvey.store(false, std::memory_order_release);
        g_pendingGalaxyScan.store(false, std::memory_order_release);
        g_galaxyScanPlanetFormId.store(0, std::memory_order_release);
        g_pendingStarMapRefresh.store(false, std::memory_order_release);
        g_starMapMenu.store(nullptr, std::memory_order_release);
        g_starMapPanelPlanet.store(0, std::memory_order_release);
    }

    // ID_93988: repopulate the StarMap selected-planet info panel from the knowledge DB. It takes TWO
    // args — the panel CONTROLLER and the PLANET ID (proven by ID_93960 calling `ID_93988(controller,
    // planetId)`, and internally `ID_94888(buf, planetId)`→`ID_94906(db, buf)` reads the DB for that
    // planet). Passing the wrong planetId (or omitting it) populates the panel for a garbage planet →
    // it renders EMPTY. (RE 2026-07-11: re/ghidra/output/starmap-{refresh,select-refresh}-decomp.)
    // (RefreshStarMapPanelData = ID_93988, declared via the id table above.)

    // True when the galaxy star-map IMenu is live. Uses the exact engine menu name
    // "GalaxyStarMapMenu" (not a loose "starmap" substring — landing UI event names also contain
    // "StarMap" and previously made a substring check true during land). Fault-safe.
    bool IsGalaxyStarMapMenuOpen()
    {
        try
        {
            auto* ui = RE::UI::GetSingleton();
            if (!ui)
                return false;
            static const RE::BSFixedString kGalaxyStarMapMenu {"GalaxyStarMapMenu"};
            return ui->IsMenuOpen(kGalaxyStarMapMenu);
        }
        catch (...)
        {
            return false;
        }
    }

    // True when a load screen is up (land/takeoff/system jump transitions often open this).
    bool IsLoadingMenuOpen()
    {
        try
        {
            auto* ui = RE::UI::GetSingleton();
            if (!ui)
                return false;
            static const RE::BSFixedString kLoadingMenu {"LoadingMenu"};
            return ui->IsMenuOpen(kLoadingMenu);
        }
        catch (...)
        {
            return false;
        }
    }

    // Orbital queue allowed only when the player is in the star map (not mid-land / load).
    // Product rule: GalaxyStarMapMenu open + ScanLevelChanged → may complete; land animation
    // (map closed / LoadingMenu) → skip.
    bool ShouldQueueOrbitalFromScanLevelChanged()
    {
        if (IsLoadingMenuOpen())
            return false;
        if (!IsGalaxyStarMapMenuOpen())
            return false;
        return true;
    }

    // Broader check for panel repaint: any live IMenu whose name contains "starmap" (case-insensitive).
    // Used only to avoid deref'ing a freed panel controller after the map UI is gone — not for Orbital.
    bool IsStarMapMenuOpen()
    {
        try
        {
            auto* ui = RE::UI::GetSingleton();
            if (!ui)
                return false;
            // Prefer the exact galaxy map name first (cheap IsMenuOpen).
            if (IsGalaxyStarMapMenuOpen())
                return true;
            auto check = [](const auto& container) -> bool {
                for (std::uint32_t i = 0; i < container.size(); ++i)
                {
                    auto* m = container[i].get();
                    if (!m)
                        continue;
                    const char* nm = m->menuName.c_str();
                    if (!nm)
                        continue;
                    std::string low = nm;
                    for (auto& ch : low)
                        if (ch >= 'A' && ch <= 'Z')
                            ch = static_cast<char>(ch + 32);
                    if (low.find("starmap") != std::string::npos)
                        return true;
                }
                return false;
            };
            return check(ui->menuArray) || check(ui->menuStack);
        }
        catch (...)
        {
            return false;
        }
    }

    // Repaint the StarMap selected-planet panel (ID_93988) after our completion, so it shows 100% in
    // place. ID_93988's arg is the star map's internal panel CONTROLLER (param_1 of ID_94011), NOT the
    // IMenu — so we must call it on the pointer StarMapRefreshCaptureHook stashed (the exact object
    // the game itself passes), never on a menu found by name (an IMenu has a different layout — doing
    // that reads controller offsets off the wrong object and corrupts memory → crash). The captured
    // controller lives exactly as long as the star-map IMenu is open, so we GATE on that. Fault-
    // guarded (the poller caller is NOT a GuardedNative). MUST run on the main thread. Returns true
    // if it repainted.
    bool RefreshStarMapPanelIfOpen()
    {
        try
        {
            void* const         controller = g_starMapMenu.exchange(nullptr, std::memory_order_acq_rel);
            const std::uint32_t planetId   = g_starMapPanelPlanet.load(std::memory_order_acquire);
            if (!controller || !planetId)
                return false;  // capture hook never fired (scan routed via ID_94004) — nothing to repaint
            if (!IsStarMapMenuOpen())
                return false;  // star map closed — controller may be gone; do not deref it

            // ID_93988(controller, planetId): the exact call the game makes to populate this panel.
            RefreshStarMapPanelData(controller, planetId);
            spdlog::info("RefreshStarMapPanel: repainted panel for planetId=0x{:08X}", planetId);
            return true;
        }
        catch (...)
        {
            spdlog::error("RefreshStarMapPanelIfOpen: caught fault — skipping panel repaint");
            return false;
        }
    }

    // Set true ONCE at kPostDataLoad, only after CheckOffsets() has proven every critical id
    // resolves against the on-disk address library. While false (address library missing / stale for
    // the running runtime — the routine post-patch "SFSE ships before versionlib" case) the feature
    // is disabled: NOTHING is bound or installed (natives, hooks, pollers, ESM, GMSTs — even
    // Papyrus::Register is skipped, because CommonLibSF's VM/UI singletons resolve via REL::ID and
    // would REX::FAIL on the failed versionlib), and no address is ever resolved. The gate in
    // GuardedNative and the hook thunks is defense-in-depth on top of that. Cleared only by restart.
    inline std::atomic<bool> g_offsetsValid {false};

    // One-shot flag for the "native call ignored" WARN in GuardedNative — shared across ALL natives
    // so the disabled/degraded state logs exactly once per process, not once per native.
    inline std::once_flag g_disabledNoticeOnce;

    // Per-HOOK install state (issue #12) — distinct from g_offsetsValid, which gates the WHOLE
    // plugin. A sig-scan miss (FindCallSite finds no matching CALL — e.g. a game patch reordered the
    // compiler's output) only takes out ONE feature path; everything else (console commands, the
    // other hook, natives) keeps working. Set true ONLY by a successful Hook::Install*() trampoline
    // write; Papyrus reads these via IsHandScannerHookInstalled/IsOrbitalScannerHookInstalled so the
    // Settings-toggle handlers (CompleteSurveyIfEnabled / _GalaxyMapScanComplete) can no-op sanely
    // instead of assuming the native hook that is SUPPOSED to invoke them is actually armed.
    inline std::atomic<bool> g_handScannerHookInstalled {false};    // ScanHook (0x80C toggle)
    // Orbital (0x80D): true when StarMapMenu_ScanPlanet event sink is registered (Scan-button path).
    // The ID_52173→ID_97853 observe hook is separate and never queues completion by itself.
    inline std::atomic<bool> g_orbitalScannerHookInstalled {false};

    // === Load-time offset self-check (non-fatal address-library probe) ==========================
    //
    // CommonLibSF resolves a REL::ID through IDDB, which calls REX::FAIL — a MessageBox +
    // TerminateProcess — the instant an id is missing or the versionlib's game version doesn't match
    // the running exe. REX::FAIL does NOT throw, so it can't be caught; the game just dies. After a
    // Starfield patch this is routine: SFSE updates first and the Address Library lags a few days, so
    // the versionlib .bin for the new runtime is absent and every player crashes on launch.
    //
    // To degrade gracefully we validate every id OURSELVES, reading the same versionlib file IDDB
    // would load but never going through REX::FAIL. Starfield's versionlib is format 5 (verified
    // against 1.16.236/242/244): a fixed 96-byte header followed by a little-endian u32[] indexed by
    // address-library id; entry 0 means "no offset for this id in this build".
    //   byte 0  : u32 format (== 5)
    //   byte 4  : u32 gameVersion[4]   (major, minor, patch, build)
    //   byte 20 : char name[64]        ("Starfield.exe")
    //   byte 84 : i32 pointerSize
    //   byte 88 : i32 dataFormat
    //   byte 92 : i32 offsetCount
    //   byte 96 : u32 offset[offsetCount]
    // The header's gameVersion[4] sits at byte 4 for formats 1/2 as well, so the version check is
    // format-independent; only the per-id offset table is format-5-specific.

    // Directory of THIS plugin DLL (…/Data/SFSE/Plugins) — where the versionlib lives, exactly as
    // CommonLibSF's IDDB locates it. Returns empty on failure (→ feature disabled). No engine derefs.
    inline std::filesystem::path GetPluginDirectory()
    {
        HMODULE self = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&GetPluginDirectory), &self) ||
            !self)
            return {};
        wchar_t buf[MAX_PATH] {};
        const auto n = GetModuleFileNameW(self, buf, MAX_PATH);
        if (n == 0 || n >= MAX_PATH)
            return {};
        return std::filesystem::path {buf}.parent_path();
    }

    // Why the probe failed — enumerated so the single ERROR line says exactly what is wrong
    // (a wrong-version file renamed to the runtime name reads very differently from a missing one).
    enum class ProbeResult
    {
        kOk,
        kFileMissing,        // no versionlib-<runtime>.bin next to the plugin (the patch-lag case)
        kBadHeader,          // unreadable / truncated / implausible header
        kVersionMismatch,    // header's game version != the running exe's version
        kUnsupportedFormat,  // header format != 5 — we can't verify ids, so FAIL CLOSED
        kIdMissing,          // an id is past the table or has a zero offset entry
    };

    inline const char* ProbeResultName(ProbeResult r)
    {
        switch (r)
        {
            case ProbeResult::kOk:                return "ok";
            case ProbeResult::kFileMissing:       return "version library file missing";
            case ProbeResult::kBadHeader:         return "version library header unreadable";
            case ProbeResult::kVersionMismatch:   return "version library is for a different game version";
            case ProbeResult::kUnsupportedFormat: return "version library format unsupported";
            case ProbeResult::kIdMissing:         return "id missing from the version library";
        }
        return "unknown";
    }

    // Parse the versionlib at `path`, verify it matches `exeVer`, and read the RVA of every critical
    // id into `rvasOut` (same order as kCriticalOffsetIds). Pure file I/O — never touches the engine,
    // never calls REX::FAIL. ANY problem fails closed: format != 5 is a failure too (we cannot verify
    // ids in a format we can't decode; trusting it would reintroduce the exact REX::FAIL crash this
    // probe exists to prevent). On kIdMissing, `missingId` receives the offending id. The parsed RVAs
    // double as the RESOLUTION source (ResolveOffsets), so there is no probe-then-resolve TOCTOU.
    inline ProbeResult ProbeVersionLib(const std::filesystem::path& path, const REL::Version& exeVer,
                                       std::array<std::uint32_t, kCriticalIdCount>& rvasOut,
                                       std::uint64_t& missingId, std::uint32_t& formatOut)
    {
        missingId = 0;
        formatOut = 0;
        rvasOut.fill(0);
        std::error_code ec;
        if (!std::filesystem::exists(path, ec))
            return ProbeResult::kFileMissing;

        std::ifstream in(path, std::ios::binary);
        if (!in)
            return ProbeResult::kBadHeader;

        std::uint32_t format  = 0;
        std::uint32_t gv[4]   = {0, 0, 0, 0};
        in.read(reinterpret_cast<char*>(&format), sizeof format);
        in.read(reinterpret_cast<char*>(gv), sizeof gv);
        if (!in)
            return ProbeResult::kBadHeader;
        formatOut = format;

        // The gameVersion[4] dwords sit at byte 4 for formats 1/2/5 alike, so check version first —
        // a mismatch is the more precise diagnosis even when the format is also unexpected.
        if (gv[0] != exeVer[0] || gv[1] != exeVer[1] || gv[2] != exeVer[2] || gv[3] != exeVer[3])
            return ProbeResult::kVersionMismatch;

        // FAIL CLOSED on any format we can't decode. Every shipped Starfield versionlib is format 5;
        // if that ever changes, this branch disables the mod (one clear ERROR) instead of letting an
        // unverified REL::ID resolve later and REX::FAIL-kill the game.
        if (format != 5)
            return ProbeResult::kUnsupportedFormat;

        char         name[64] {};
        std::int32_t ptrSize = 0, dataFormat = 0, count = 0;
        in.read(name, sizeof name);
        in.read(reinterpret_cast<char*>(&ptrSize), sizeof ptrSize);
        in.read(reinterpret_cast<char*>(&dataFormat), sizeof dataFormat);
        in.read(reinterpret_cast<char*>(&count), sizeof count);
        if (!in || count <= 0 || static_cast<std::uint64_t>(count) > 0x0800'0000ull)  // sane upper bound
            return ProbeResult::kBadHeader;

        const auto               entryCount = static_cast<std::uint64_t>(count);
        constexpr std::streamoff kDataStart = 96;  // == sizeof(HEADER_V5)
        for (std::size_t k = 0; k < kCriticalIdCount; ++k)
        {
            const auto id = kCriticalOffsetIds[k];
            if (id >= entryCount)
            {
                missingId = id;
                return ProbeResult::kIdMissing;
            }
            in.seekg(kDataStart + static_cast<std::streamoff>(id) * 4, std::ios::beg);
            std::uint32_t offset = 0;
            in.read(reinterpret_cast<char*>(&offset), sizeof offset);
            if (!in || offset == 0)
            {
                missingId = id;
                return ProbeResult::kIdMissing;
            }
            rvasOut[k] = offset;
        }
        return ProbeResult::kOk;
    }

    // Show a non-fatal, NON-BLOCKING notice so a player who never reads the SFSE log still learns why
    // the mod is inert (detached thread: the game's load thread is not held up; the game keeps
    // running). This is the only honest player-visible channel when disabled — the Papyrus/UI path
    // needs engine singletons that resolve via REL::ID, which is exactly what we can't touch.
    inline void ShowDisabledNotice(const std::string& text)
    {
        try
        {
            std::thread([text] {
                MessageBoxA(nullptr, text.c_str(), "Complete Planet Survey", MB_OK | MB_ICONWARNING);
            }).detach();
        }
        catch (const std::exception& e)
        {
            // Worst case the notice doesn't show; the ERROR log line still exists.
            spdlog::warn("ShowDisabledNotice: could not spawn the notice thread ({})", e.what());
        }
        catch (...)
        {
            spdlog::warn("ShowDisabledNotice: could not spawn the notice thread (unknown error)");
        }
    }

    // Log the single disable ERROR line AND show the player notice with the SAME reason text, then
    // return false — used by EVERY disable path in CheckOffsets so no failure is log-only.
    inline bool DisableWithReason(const std::string& runtime, const std::string& reason)
    {
        spdlog::error("CompletePlanetSurvey disabled: {} (runtime {})", reason, runtime);
        ShowDisabledNotice(std::format(
            "Complete Planet Survey is DISABLED for this game version ({}).\n\n"
            "Reason: {}.\n\n"
            "The game will run normally; the mod does nothing until an updated "
            "Address Library (version library) for this runtime is installed.",
            runtime.empty() ? "unknown" : runtime, reason));
        return false;
    }

    // Sig-scan-miss notice (issue #12) — SCOPED to one hook, unlike DisableWithReason above which
    // disables the whole plugin. FindCallSite missing its target CALL means a game/compiler build
    // reordered the outer function's code so the byte scan no longer finds it (e.g. after a Starfield
    // patch); everything else the plugin does (console commands, natives, the other hook) is
    // unaffected, so we do NOT touch g_offsetsValid/g_degraded here — only the caller marks its own
    // g_*HookInstalled flag false (the default) and the affected Settings toggle becomes an inert
    // no-op until a future build's byte pattern matches again. The caller's ERROR line names each
    // miss individually; the player-visible notice shows AT MOST ONCE per process (the once_flag) —
    // if BOTH scan hooks miss (the likely case when the game rebuilds, since they share the same
    // notify target), one MessageBox naming the first miss and pointing at the log beats stacking
    // two — so a player who never opens the SFSE log still learns why the toggles do nothing.
    inline std::once_flag g_hookMissingNoticeOnce;

    inline void NotifyHookMissing(const std::string& featureName)
    {
        std::call_once(g_hookMissingNoticeOnce, [&featureName] {
            // MessageBoxA: ASCII only (em-dashes become mojibake in the player-facing dialog).
            ShowDisabledNotice(std::format(
                "Complete Planet Survey: the {} scan-hook could not be installed on this game build "
                "(signature scan miss).\n\n"
                "Auto-complete-on-scan for that feature is disabled until an updated build restores it "
                "(any other scan-hook failures are listed in the SFSE log). "
                "Everything else - including the console completion commands - still works normally.",
                featureName));
        });
    }

    // SizeOfImage of the module at `base`, read from its in-memory PE headers (all guarded).
    // Returns 0 on any inconsistency.
    inline std::uint32_t ModuleSizeOfImage(std::uintptr_t base)
    {
        if (!base)
            return 0;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000)
            return 0;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            return 0;
        return nt->OptionalHeader.SizeOfImage;
    }

    // Non-fatal load-time gate. True IFF every critical id resolves against the on-disk versionlib
    // for the running runtime; on success it also stashes moduleBase + each id's RVA (the resolution
    // source for ResolveOffsets / Hook::Install*). On failure it logs ONE clear ERROR line naming the
    // cause and returns false; the caller then binds nothing and never resolves an id, so REX::FAIL
    // can never fire. The exe version is read via REL::GetFileVersion (returns nullopt on failure) —
    // NOT REX::FModule::GetFileVersion(), which dereferences that optional unchecked (UB, uncatchable).
    inline bool CheckOffsets()
    {
        std::string runtime;  // best-known runtime version string, for the disable messages
        try
        {
            // Running exe path + version, all failure-checked (no REX helpers that FAIL or deref
            // an empty optional).
            wchar_t exeBuf[MAX_PATH] {};
            const auto exeLen = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
            if (exeLen == 0 || exeLen >= MAX_PATH)
                return DisableWithReason(runtime, "could not determine the game executable path");
            const auto exeVerOpt = REL::GetFileVersion(std::wstring_view {exeBuf, exeLen});
            if (!exeVerOpt)
                return DisableWithReason(runtime, "could not read the game executable's version info");
            const auto exeVer = *exeVerOpt;
            runtime           = exeVer.string();

            const auto dir = GetPluginDirectory();
            if (dir.empty())
                return DisableWithReason(runtime, "could not locate the plugin directory to verify the address library");
            const auto file = dir / (L"versionlib-" + exeVer.wstring(L"-") + L".bin");

            std::array<std::uint32_t, kCriticalIdCount> rvas {};
            std::uint64_t missingId = 0;
            std::uint32_t format    = 0;
            const auto    result    = ProbeVersionLib(file, exeVer, rvas, missingId, format);
            if (result != ProbeResult::kOk)
            {
                std::string detail = ProbeResultName(result);
                if (result == ProbeResult::kIdMissing)
                    detail += std::format(" (id {})", missingId);
                else if (result == ProbeResult::kUnsupportedFormat)
                    detail += std::format(" (format {})", format);
                return DisableWithReason(runtime,
                                         std::format("address library has no offsets for this runtime — waiting for an "
                                                     "updated version library [{}: {}]",
                                                     file.filename().string(), detail));
            }

            const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
            if (!base)
                return DisableWithReason(runtime, "could not determine the game module base address");

            // Sanity: every parsed RVA must fall inside the loaded module image. A corrupt/mismatched
            // versionlib could otherwise hand us addresses outside Starfield.exe entirely.
            const auto imageSize = ModuleSizeOfImage(base);
            if (imageSize == 0)
                return DisableWithReason(runtime, "could not read the game module's PE headers");
            for (std::size_t k = 0; k < kCriticalIdCount; ++k)
            {
                if (rvas[k] >= imageSize)
                    return DisableWithReason(runtime,
                                             std::format("version library entry for id {} points outside the game "
                                                         "module (rva 0x{:X} >= image size 0x{:X}) — corrupt file?",
                                                         kCriticalOffsetIds[k], rvas[k], imageSize));
            }

            g_moduleBase  = base;
            g_criticalRva = rvas;
            spdlog::info("CheckOffsets: all {} critical address-library ids resolve for runtime {} ({})",
                         kCriticalIdCount, runtime, file.filename().string());
            return true;
        }
        catch (const std::exception& e)
        {
            return DisableWithReason(runtime, std::format("address-library self-check failed ({})", e.what()));
        }
        catch (...)
        {
            return DisableWithReason(runtime, "address-library self-check failed (unknown)");
        }
    }

    // Bind every Relocation global directly from moduleBase + the RVA the probe parsed. Called ONCE
    // at kPostDataLoad, ONLY after CheckOffsets() returned true. OUR globals never go through
    // REL::ID / the IDDB, so THIS resolution cannot reach REX::FAIL (no TOCTOU: the probe's parse is
    // the source). CommonLibSF-internal ids still resolve via IDDB inside CommonLibSF — that set is
    // covered by the CPS_PROBEONLY_IDS probe entries. The assignment list is GENERATED from the same
    // CPS_RELOC_IDS table as the declarations and the probe list, so it cannot drift.
    inline void ResolveOffsets()
    {
#define CPS_X3(name, id, type) name = CriticalAddress(Ids::Idx::name);
        CPS_RELOC_IDS(CPS_X3)
#undef CPS_X3
        spdlog::info("ResolveOffsets: bound {} address-library relocations (direct RVA, no IDDB)", kRelocIdCount);
    }

    // Opt-in "Instant Scan" (Settings > Gameplay, GPOF 0x80E, default OFF): one hand scan completes a
    // species. Owner's definition (2026-12-06): "scan this once, but make it count the number of times
    // required" — and flipping the setting must NEVER change any survey state.
    //
    // HISTORY — why this is not a game-setting override any more. v1.6.0 forced the scanner's
    // required-count GMSTs (iHandScanner{Animal,Plants}CountBase) to 1 for everyone; the first toggle
    // version applied 1/1 only while the toggle was on. Both are wrong by construction: the game
    // stores a scan COUNT per species and compares it with the LIVE requirement every time it works
    // out the survey (ID_97851), so changing the requirement re-judges every stored count. A species
    // scanned 1-7 times flipped between "done" and "partial" with the toggle, with no scan at all.
    //
    // NOW: the GMSTs are never written. The values loaded at kPostDataLoad are only READ (they are
    // the full count a single scan must add). While the toggle is on, InstantScanHook raises the
    // scan-delta byte the engine's own per-scan writer (ID_52158) is about to add, from 1 to
    // (requirement - current count). The engine then does everything itself, exactly as on the last
    // of 8 real scans: count, percent, the newly flag, scan XP, the scanner markers, the scan event,
    // Statistics and the survey check. The toggle only decides what the NEXT scan adds.
    inline std::int32_t g_vanillaAnimalScanCount {-1};  // -1 = not captured (setting missing)
    inline std::int32_t g_vanillaPlantScanCount {-1};
    inline std::atomic<bool> g_instantScanEnabled {false};        // the toggle, as last read by _SyncInstantScan
    inline std::atomic<bool> g_instantScanHookInstalled {false};  // InstantScanHook armed (ID_52157 -> ID_52158)

    void CaptureVanillaScanCounts()
    {
        auto* settings = RE::GameSettingCollection::GetSingleton();
        if (!settings)
        {
            spdlog::warn("CaptureVanillaScanCounts: GameSettingCollection singleton null — Instant Scan unavailable");
            return;
        }
        g_vanillaAnimalScanCount = settings->GetSetting<std::int32_t>("iHandScannerAnimalCountBase", -1);
        g_vanillaPlantScanCount  = settings->GetSetting<std::int32_t>("iHandScannerPlantsCountBase", -1);
        if (const auto strict = std::max(g_vanillaAnimalScanCount, g_vanillaPlantScanCount); strict > 0)
            g_strictScanCount.store(strict, std::memory_order_relaxed);
        spdlog::info("CaptureVanillaScanCounts: iHandScannerAnimalCountBase={} iHandScannerPlantsCountBase={}",
                     g_vanillaAnimalScanCount, g_vanillaPlantScanCount);
    }

    // One planet's part of the top-up: every authored species slot (canonical key, and the raw form
    // id key where it differs) that NeedsTopUp gets the full count. Returns the slots topped up.
    int TopUpPlanetSpeciesSlots(std::uint8_t* subobj, std::uint32_t planetId, const std::vector<std::uint32_t>& list)
    {
        int here = 0;
        for (const auto sf : list)
        {
            std::uint32_t key = CanonicalFormId(RE::TESForm::LookupByID(sf));
            if (key == 0)
                key = sf;
            const std::uint32_t keys[2] = {key, sf};
            const int           nKeys   = (sf != key) ? 2 : 1;
            for (int k = 0; k < nKeys; ++k)
            {
                const auto st = ReadSpeciesSlotState(subobj, keys[k]);
                if (!st.NeedsTopUp())
                    continue;
                if (TopUpSpeciesSlot(subobj, keys[k], st))
                {
                    ++here;
                    spdlog::debug("InstantScan: planet 0x{:08X} species 0x{:08X} key 0x{:08X} scan count {} -> {}",
                                  planetId, sf, keys[k], st.count, StrictScanCount());
                }
            }
        }
        return here;
    }

    bool CompletionRunActive()
    {
        std::lock_guard lock(g_runGateMtx);
        return g_runActive;
    }

    // Repair saves written by OLDER versions of this mod. Those lowered the game's scan requirement
    // to 1 (v1.6.0 for everyone; the first toggle builds while the toggle was on), so a species
    // "completed" there is stored with a count of 1-7 and the percent byte at 100. The game judges
    // the stored count against the real requirement, so under the untouched game settings those
    // species read as partly scanned and their planet as below 100%. This pass walks every life
    // planet the player has a knowledge entry for and raises such a count (percent byte at 100,
    // count below StrictScanCount) to the normal requirement. New scans never need it: the Instant
    // Scan hook makes the engine store the full count itself.
    // SILENT by design: the game already sent the scan event, XP and Statistics when the player
    // scanned them, and no survey check runs (the planet is being restored, not completed —
    // a survey-complete here would be a second one). Run from the SetInstantScan native, i.e. after
    // every save load, loading screen and Pause/Settings close — whatever the toggle's value; after
    // the first pass on a save there is nothing left to raise. Skipped while a completion run holds
    // the gate (that run tops up the planets it touches itself) and when the plugin data is unusable.
    // Bounded by the authored species lists; per-planet fault isolation.
    int TopUpInstantScannedSpecies()
    {
        if (CompletionRunActive())
            return 0;
        if (!Esm::GetParseHealth().Usable())
            return 0;
        const auto db = GetKnowledgeDB();
        if (!db)
            return 0;
        int species = 0, planets = 0, faulted = 0;
        for (const auto& [planetId, list] : Esm::GetPlanetSpecies())
        {
            try
            {
                std::uint8_t* const subobj = ResolvePlanetSubobj(db, planetId);
                if (!subobj)
                    continue;  // never discovered -> nothing scanned there
                const int here = TopUpPlanetSpeciesSlots(subobj, planetId, list);
                if (here > 0)
                {
                    ++planets;
                    species += here;
                    spdlog::info("InstantScanRepair: planet 0x{:08X} — {} species slot(s) had a scan count below the "
                                 "normal requirement -> raised to {}",
                                 planetId, here, StrictScanCount());
                }
            }
            catch (...)
            {
                ++faulted;
            }
        }
        if (species > 0)
            spdlog::info("InstantScanRepair: {} species slot(s) on {} planet(s) were one-scan completions from an older "
                         "version; their scan count is now raised to the game's normal requirement (no event, "
                         "no XP, no Statistics change)",
                         species, planets);
        if (faulted > 0)
            spdlog::warn("InstantScanRepair: {} planet(s) faulted and were skipped", faulted);
        return species;
    }

    // The ctx ID_52157 builds on its stack and hands to the per-scan writer ID_52158 as its first
    // argument (re/ghidra/output/real-scan-chain.txt; ID_52158 reads the delta at the moment it calls
    // the count writer: `ID_124898(subobj, ctx[+4], *(u8*)(ctx + 8))`).
    constexpr std::size_t kScanCtxPlanetIdOff = 0x00;  // u32 planet id (ID_52188)
    constexpr std::size_t kScanCtxSpeciesOff  = 0x04;  // u32 species form id = the slot key
    constexpr std::size_t kScanCtxDeltaOff    = 0x08;  // u8 scans to add; ID_52157 always writes the immediate 1
    // ID_52157's OTHER stack struct, the one it later hands to the survey check (ID_97853): it sits
    // 0x30 below the scan ctx in the same frame ([RSP+0x38] vs [RSP+0x68], verified in the 1.16.244
    // disassembly 2026-12-06) and is filled BEFORE the writer is called: {u32 planetId, f32 prevPct,
    // u8 reason, u8 alreadyComplete}. The reason byte is ID_52157's param_3 — WHO is scanning:
    //   8   the hand scanner scanning a plant / creature ref: ID_90506 -> ID_83008(ref, 1, 8) ->
    //       ID_83038 (flora) / ID_52160 (fauna) -> ID_52157      <- the only one Instant Scan boosts
    //   7   ID_90506's other, direct ID_52157 call (player ref, a different form — not the species)
    //   0xD Papyrus ObjectReference.SetScanned (ID_118472)
    //   0xB ID_52158's own recursion for linked marker forms   (vanilla: +1 per parent scan)
    //   6   map-marker forms (ID_52163); 4 / 9 / 10 / 0: ID_94001 / ID_60738 / ID_100770 / ID_99938
    // (callers re-read in the live 1.16.244 project 2026-12-06; ID_52160 is only called from ID_83008.)
    // The planet id stored there doubles as a layout fingerprint: if it does not match the scan ctx's
    // planet id, this is not the frame we know (another game build) and nothing is changed.
    constexpr std::ptrdiff_t kScanCtxToSurveyCtx    = -0x30;
    constexpr std::size_t    kSurveyCtxPlanetIdOff  = 0x00;
    constexpr std::size_t    kSurveyCtxReasonOff    = 0x08;
    constexpr std::uint8_t   kScanReasonHandScanner = 8;

    // INSTANT SCAN, the behaviour. Called from InstantScanHook BEFORE the engine's per-scan writer
    // runs, on the game's own scan thread, inside the shared database scope ID_52157 has already
    // entered. Reads one slot (pure lookup — the same lookup the writer does next) and, for a plant
    // or creature that the HAND SCANNER is scanning and that is not complete yet, changes the delta
    // byte from 1 to what is still missing.
    // The engine's completion test is `old < required && required <= new` (and percent is clamped to
    // 100), so landing exactly on the base requirement completes it under any perk state. Touches
    // nothing but that one byte of the caller's stack ctx; anything unexpected leaves the scan as the
    // game made it (a normal +1). Never throws.
    void BoostScanDeltaForInstantScan(void* ctxRaw) noexcept
    {
        try
        {
            if (!ctxRaw || !g_instantScanEnabled.load(std::memory_order_acquire))
                return;
            auto* const ctx      = static_cast<std::uint8_t*>(ctxRaw);
            const auto  planetId = *reinterpret_cast<const std::uint32_t*>(ctx + kScanCtxPlanetIdOff);
            const auto  key      = *reinterpret_cast<const std::uint32_t*>(ctx + kScanCtxSpeciesOff);
            auto&       delta    = *(ctx + kScanCtxDeltaOff);
            // Layout sanity: the game only ever passes 1 here, and the survey-check struct in the same
            // frame carries the same planet id. Anything else means this is not the frame we know (a
            // patched build) -> leave the scan alone, and say so once.
            const auto* const surveyCtx = ctx + kScanCtxToSurveyCtx;
            if (!planetId || !key || delta != 1 ||
                *reinterpret_cast<const std::uint32_t*>(surveyCtx + kSurveyCtxPlanetIdOff) != planetId)
            {
                static std::atomic<bool> warned {false};
                if (!warned.exchange(true))
                    spdlog::error("InstantScan: the game's scan context does not look as expected (planet 0x{:08X}, "
                                  "species 0x{:08X}, step {}) -> Instant Scan is inactive on this game build; "
                                  "scans count once, as in vanilla",
                                  planetId, key, delta);
                return;
            }
            const std::uint8_t reason = *(surveyCtx + kSurveyCtxReasonOff);
            auto* const form = RE::TESForm::LookupByID(key);
            if (!form)
                return;
            const auto         ft   = form->GetFormType();
            const std::int32_t base = ft == RE::FormType::kNPC_   ? g_vanillaAnimalScanCount
                                      : ft == RE::FormType::kFLOR ? g_vanillaPlantScanCount
                                                                  : -1;  // resources etc.: one scan is the requirement
            if (base <= 1)
                return;  // not a plant / creature, or the setting was never captured
            if (reason != kScanReasonHandScanner)
            {
                // A plant / creature scan that did not come from the hand scanner (a script's
                // SetScanned, a linked form): Instant Scan is about hand scans only. Logged so a
                // hand-scan path with an unexpected reason would show up in a test log.
                spdlog::info("InstantScan: planet 0x{:08X} species 0x{:08X} scanned by something other than the hand "
                             "scanner (reason {}) -> counts once, as in vanilla",
                             planetId, key, reason);
                return;
            }
            const auto need = static_cast<std::uint8_t>(std::min<std::int32_t>(base, kDefaultScanDelta));
            const auto db   = GetKnowledgeDB();
            auto* const subobj = db ? ResolvePlanetSubobj(db, planetId) : nullptr;
            if (!subobj)
                return;  // no knowledge entry: the writer returns without writing too
            const auto st = ReadSpeciesSlotState(subobj, key);
            if (st.count >= need)
                return;  // already at the requirement (the scanner should not offer it) -> plain +1
            delta = static_cast<std::uint8_t>(need - st.count);
            spdlog::info("InstantScan: planet 0x{:08X} species 0x{:08X} ({}) scan count {} -> {} in this one scan "
                         "(game requirement untouched; the game's own scan routine completes it)",
                         planetId, key, ft == RE::FormType::kNPC_ ? "creature" : "plant", st.count, need);
        }
        catch (...)
        {
            spdlog::warn("InstantScan: could not raise the scan step (fault) -> this scan counts once, as in vanilla");
        }
    }

    // Record the toggle. Writes NO game setting and no save data: it only decides what the next hand
    // scan adds. Idempotent; logs on a change. Returns true when the requested state is in effect
    // (false: Instant Scan cannot work this session — hook missing or the base counts unreadable).
    bool SetInstantScan(bool enabled)
    {
        const bool usable = g_instantScanHookInstalled.load(std::memory_order_acquire) &&
                            g_vanillaAnimalScanCount > 0 && g_vanillaPlantScanCount > 0;
        const bool want = enabled && usable;
        const bool was  = g_instantScanEnabled.exchange(want, std::memory_order_acq_rel);
        if (enabled && !usable)
        {
            static std::atomic<bool> warned {false};
            if (!warned.exchange(true))
                spdlog::error("SetInstantScan: the setting is ON but Instant Scan is unavailable this session (scan "
                              "hook installed={}, base counts animal={} plants={}) -> hand scanning stays vanilla",
                              g_instantScanHookInstalled.load(), g_vanillaAnimalScanCount, g_vanillaPlantScanCount);
            return false;
        }
        if (was != want)
            spdlog::info("SetInstantScan: {} (game scan settings untouched: animal={} plants={}; nothing in the "
                         "save changes when this flips)",
                         want ? "ON -> the next single scan of a plant / creature counts as the full requirement"
                              : "OFF -> scans count once, as in vanilla",
                         g_vanillaAnimalScanCount, g_vanillaPlantScanCount);
        return true;
    }
}  // namespace Engine

namespace Papyrus
{
    // Every bound native is registered through GuardedNative<>::call (see the CPS_GUARDED /
    // CPS_GUARDED_PURE macros used in Register) rather than bound directly. This traps any C++
    // exception OR — because src/ is compiled /EHa — any structured fault such as an access
    // violation, logs it, and returns a safe default. An uncaught fault crossing into the Papyrus
    // VM's C call frame is undefined behaviour / a silent CTD with no log line. After the first
    // fault we latch Engine::g_degraded so later natives bail to defaults instead of re-faulting
    // on a bad offset.
    //
    // RequiresEngine=false (CPS_GUARDED_PURE) marks natives that are PURE — string parsing /
    // logging only, no engine pointers, no offsets — so they stay live in a DEGRADED session
    // (g_degraded latched after a caught fault). Gating those would make the console UX lie
    // (e.g. CategoriesValid returning false for a valid "all" reads as "unknown category").
    // Note the offsets-invalid state can't reach any native in practice: when CheckOffsets fails,
    // Papyrus::Register is never called, so nothing is bound — the g_offsetsValid check below is
    // defense-in-depth only.
    template <class T, T fn, bool RequiresEngine = true>
    struct GuardedNative;

    template <class Ret, class... Args, Ret (*fn)(std::monostate, Args...), bool RequiresEngine>
    struct GuardedNative<Ret (*)(std::monostate, Args...), fn, RequiresEngine>
    {
        static Ret call(std::monostate self, Args... args)
        {
            // Feature-disabled (no valid offsets for this runtime) OR latched-degraded (a prior
            // fault): no-op to a neutral default without touching a single engine pointer. Logged
            // ONCE per process (not per call — a galaxy sweep would spam thousands of lines).
            if constexpr (RequiresEngine)
            {
                if (!Engine::g_offsetsValid.load(std::memory_order_acquire) ||
                    Engine::g_degraded.load(std::memory_order_acquire))
                {
                    std::call_once(Engine::g_disabledNoticeOnce, [] {
                        spdlog::warn("[native] call ignored — CompletePlanetSurvey is {} (further ignored calls are not logged)",
                                     Engine::g_offsetsValid.load(std::memory_order_acquire)
                                         ? "degraded after a caught fault"
                                         : "disabled (address library offsets unavailable)");
                    });
                    if constexpr (!std::is_void_v<Ret>)
                        return Ret {};
                    else
                        return;
                }
            }
            try
            {
                return fn(self, args...);
            }
            catch (const std::exception& e)
            {
                Engine::g_degraded.store(true, std::memory_order_release);
                spdlog::error("[native] caught exception: {} — disabling further native calls this session", e.what());
            }
            catch (...)
            {
                Engine::g_degraded.store(true, std::memory_order_release);
                spdlog::error("[native] caught access violation / unknown fault — disabling further native calls this session");
            }
            if constexpr (!std::is_void_v<Ret>)
                return Ret {};
        }
    };

#define CPS_GUARDED(FN) (&GuardedNative<decltype(&FN), &FN>::call)
#define CPS_GUARDED_PURE(FN) (&GuardedNative<decltype(&FN), &FN, false>::call)

    // Mark a trait keyword as known on the planet. Fires the trait progress event
    // (so UI notifications behave like a natural scan discovery).
    bool MarkTraitKnownForPlanet(std::monostate, RE::TESForm* planetForm, RE::BGSKeyword* keyword)
    {
        const auto planetId = Engine::ReadPlanetId(planetForm);
        if (!planetId || !keyword)
            return false;
        return Engine::MarkTraitKnown(planetId, keyword);
    }

    void DebugLog(std::monostate, RE::BSFixedString msg)
    {
        spdlog::info("[papyrus] {}", msg.c_str());
    }

    // ERROR-level sibling of DebugLog (issue #12 review): Papyrus has no log-level primitive of its
    // own, so genuine script-side failures (e.g. ResolveEsmForm's missing / wrong-type pinned form)
    // route here and land at spdlog ERROR — greppable as [E] and never dropped by a level cap —
    // instead of INFO lines that merely contain the word "ERROR". PURE like DebugLog: it must stay
    // live in a degraded session precisely because it reports failures.
    void DebugLogError(std::monostate, RE::BSFixedString msg)
    {
        spdlog::error("[papyrus] {}", msg.c_str());
    }

    // PURE: true only when this DLL was built without NDEBUG (xmake mode.debug). releasedbg/CI/ship
    // builds define NDEBUG and return false — Papyrus uses this to hide author-facing MessageBox
    // result dialogs while still logging + toasting a short result for players.
    bool IsDebugBuild(std::monostate)
    {
#ifdef NDEBUG
        return false;
#else
        return true;
#endif
    }

    // Production species green step 1 (historical name: was an RE probe that became the real path).
    // Writes +0x21 scan-flag / +0x20 percent under the canonical species key via
    // MarkEsmSpeciesForPlanet → MarkSpeciesScannedForPlanet → ID_124898/ID_124899.
    // No spawn, no SetScanned. Returns species written: n>0 entry resolved; n==0 no knowledge entry.
    // `kind`: 0=both, 1=flora, 2=fauna (Papyrus contract — see Engine::SpeciesKind).
    std::int32_t TestDirectGreen(std::monostate, RE::TESForm* planetForm, std::int32_t kind)
    {
        if (!planetForm)
            return -1;
        const auto planetId = Engine::ReadPlanetId(planetForm);
        if (!planetId)
            return -1;

        const auto speciesKind = Engine::ToSpeciesKind(kind);

        // Diagnostic: log each species' esm id vs the ID_83006 canonical id BEFORE the write, so
        // the result is self-explaining. (REMAPPED) = canonical differs from esm (the case the raw
        // write was missing); (NO-CANON) = ID_83006 returned 0 (we fall back to the raw id).
        const auto& m  = Esm::GetPlanetSpecies();
        const auto  it = m.find(planetId);
        if (it != m.end())
        {
            int remapped = 0, nocanon = 0;
            for (const auto sf : it->second)
            {
                if (!Engine::SpeciesMatchesKind(sf, speciesKind))
                    continue;
                const auto canon = Engine::CanonicalFormId(RE::TESForm::LookupByID(sf));
                const char* tag  = (canon == 0) ? " (NO-CANON)" : (canon != sf ? " (REMAPPED)" : "");
                if (canon == 0)
                    ++nocanon;
                else if (canon != sf)
                    ++remapped;
                spdlog::debug("TestDirectGreen species: esm=0x{:08X} canonical=0x{:08X}{}", sf, canon, tag);
            }
            spdlog::debug("TestDirectGreen: {} remapped, {} no-canon of {} species on planet 0x{:08X}",
                         remapped, nocanon, it->second.size(), planetId);
        }

        // Survey totals BEFORE the species writes: if these writes tip the planet to 100%, the check
        // below fires survey-complete here; TestBuildArray then sees an already-complete planet and
        // does not fire again (and vice versa if the marker build is what tips it).
        const auto before = Engine::ReadSurveyTotals(planetId);
        const auto n      = Engine::MarkEsmSpeciesForPlanet(planetId, speciesKind);
        spdlog::debug("TestDirectGreen: planetId=0x{:08X} kind={} -> +0x21 written (canonical key) for {} species",
                      planetId, static_cast<std::int32_t>(speciesKind), n);
        if (n > 0)
            Engine::NotifySurveyProgress(planetId, before, "SpeciesScan");
        return n;
    }

    // Production species green step 2 (historical name). Builds slot+0x08 marker arrays from
    // Esm::GetSpeciesMarkers + actor markers + the PERK-GATED markers the player's perks unlock (what a
    // real hand scan evaluates against PlayerRef — HandScannerAnyDomesticate 0x002634BD here is what the
    // outpost Greenhouse / Animal Husbandry lists test). APPEND-ONLY: a slot that already holds markers
    // keeps them and gains only the missing ones, so re-running a completion on a planet an older version
    // completed (no perk markers) upgrades it in place. Written under the canonical key AND, where it
    // differs, the raw species FormID key. Call after TestDirectGreen. Returns slots changed.
    // `kind`: 0=both, 1=flora, 2=fauna (Papyrus contract — see Engine::SpeciesKind).
    std::int32_t TestBuildArray(std::monostate, RE::TESForm* planetForm, std::int32_t kind)
    {
        if (!planetForm)
            return -1;
        const auto planetId = Engine::ReadPlanetId(planetForm);
        const auto db       = Engine::GetKnowledgeDB();
        if (!db)
            return -1;
        const auto subobj = Engine::ResolvePlanetSubobj(db, planetId);
        if (!subobj)
        {
            spdlog::debug("TestBuildArray: no knowledge entry for planet 0x{:08X} (run TestDirectGreen first)", planetId);
            return 0;
        }
        const auto base    = reinterpret_cast<std::uintptr_t>(subobj);
        const auto hashmap = base + Engine::kSpeciesHashmapOff;
        const auto& m  = Esm::GetPlanetSpecies();
        const auto  it = m.find(planetId);
        if (it == m.end())
            return 0;

        // Engine survey totals BEFORE this call's writes (see the survey check at the end).
        const auto surveyBefore = Engine::ReadSurveyTotals(planetId);
        const auto speciesKind  = Engine::ToSpeciesKind(kind);
        // The player's gating-perk ranks, read ONCE per planet (same test a live scan makes on PlayerRef).
        const auto playerPerks = Engine::GetPlayerGatingPerks();

        // Resolve (re-creating via the engine path if missing) the slot for `key`; 0 if unresolved.
        // Slots/hashEnd are re-read every time: a recreate can grow/rehash the map (the engine moves
        // entries, so earlier slots' data survives; each key re-resolves its own slot -> no stale write).
        const auto resolveSlot = [&](std::uint32_t key) -> std::uintptr_t {
            for (int attempt = 0; attempt < 2; ++attempt)
            {
                const auto hashEnd = *reinterpret_cast<std::uint64_t*>(base + Engine::kSpeciesHashEndOff);
                const auto slots   = *reinterpret_cast<std::uintptr_t*>(base + Engine::kSpeciesSlotsPtrOff);
                const auto idx     = Engine::HashSpeciesSlot(hashmap, &key);
                if (idx != hashEnd && slots)
                    return slots + idx * Engine::kSpeciesSlotStride;
                if (attempt == 0)  // missing -> create via the SAME engine path (no hand allocator poke)
                    Engine::MarkSpeciesScannedForPlanet(planetId, key, Engine::kDefaultScanDelta, subobj);
            }
            return 0;
        };

        enum class Write { kNone, kBuilt, kAppended };
        // Append every marker in `markers` the slot does not already hold (engine grow path). A slot
        // whose array header is malformed is reset first (the only case we touch the header).
        const auto writeSlot = [&](std::uintptr_t slotAddr, const std::vector<std::uint32_t>& markers,
                                   std::size_t& added) -> Write {
            added               = 0;
            const auto arrBegin = *reinterpret_cast<std::uintptr_t*>(slotAddr + Engine::kSpeciesSlotArrBeginOff);
            const auto arrEnd   = *reinterpret_cast<std::uintptr_t*>(slotAddr + Engine::kSpeciesSlotArrEndOff);
            const bool empty    = arrBegin == 0 || arrEnd == arrBegin;
            const bool valid    = (arrBegin == 0 && arrEnd == 0) ||
                               (arrBegin != 0 && arrEnd >= arrBegin && (arrEnd - arrBegin) <= Engine::kMaxSpeciesAttrBytes &&
                                ((arrEnd - arrBegin) % 4) == 0);
            std::vector<std::uint32_t> have;
            if (!valid)
            {
                *reinterpret_cast<std::uintptr_t*>(slotAddr + Engine::kSpeciesSlotArrBeginOff) = 0;
                *reinterpret_cast<std::uintptr_t*>(slotAddr + Engine::kSpeciesSlotArrEndOff)   = 0;
                *reinterpret_cast<std::uintptr_t*>(slotAddr + Engine::kSpeciesSlotArrCapOff)   = 0;
            }
            else if (!empty)
            {
                const auto* p = reinterpret_cast<const std::uint32_t*>(arrBegin);
                have.assign(p, p + (arrEnd - arrBegin) / 4);
            }
            for (const auto id : markers)
            {
                if (std::find(have.begin(), have.end(), id) != have.end())
                    continue;
                Engine::PushSpeciesAttr(slotAddr, id);
                have.push_back(id);
                ++added;
            }
            if (added == 0)
                return Write::kNone;
            return (empty || !valid) ? Write::kBuilt : Write::kAppended;
        };

        // Marker source: Esm::GetSpeciesMarkers — the per-species slot+0x08 set derived PURELY from the
        // loaded plugin files (no game, no visiting, no live instance), so fauna greens remotely. A species
        // is recovered (not left silently blue) when its slot doesn't resolve or the derivation returns
        // nothing; each per-species outcome logs.
        int built = 0, appended = 0, slotMiss = 0, fallbackUsed = 0, alreadyComplete = 0, perkSpecies = 0;
        for (const auto sf : it->second)
        {
            if (!Engine::SpeciesMatchesKind(sf, speciesKind))
                continue;  // kind filter: flora-only / fauna-only
            auto* const form = RE::TESForm::LookupByID(sf);
            if (!form)
                continue;
            // Slot keyed by the SAME key TestDirectGreen wrote +0x21 under (green needs +0x21 AND +0x08
            // on ONE slot). CanonicalFormId is 0/NO-CANON for bare forms, so both fall back to the raw id.
            std::uint32_t key = Engine::CanonicalFormId(form);
            if (key == 0)
                key = sf;

            // Compute the FULL expected marker set for this species FIRST (before touching the slot).
            std::vector<std::uint32_t> markers   = Esm::GetSpeciesMarkers(sf, planetId);
            const auto                 actorMark = Esm::GetSpeciesActorMarkers(sf);
            const auto                 perkMark  = Esm::GetSpeciesPerkMarkers(sf, playerPerks, planetId);
            markers.insert(markers.end(), actorMark.begin(), actorMark.end());
            if (markers.empty())
            {
                // ESM derivation produced nothing for this species. Rather than leave it BLUE, write the
                // two universal attribute ids present in every dumped species, so the outline still greens
                // with a non-empty +0x08. Logged so we can see which species the derivation misses.
                markers = {Engine::kUniversalMarkerA, Engine::kUniversalMarkerB};
                ++fallbackUsed;
                spdlog::info("TestBuildArray: species 0x{:08X} had NO esm-derived markers -> FALLBACK universal set (would have been blue)", sf);
            }
            for (const auto id : perkMark)
                if (std::find(markers.begin(), markers.end(), id) == markers.end())
                    markers.push_back(id);
            if (!perkMark.empty())
                ++perkSpecies;

            // Canonical key (the outline) first, then the raw species FormID key when it differs (the id
            // a scanned form's own formID resolves to — what the outpost unlock test ID_83042 looks up).
            const std::uint32_t keys[2] = {key, sf};
            const int           nKeys   = (sf != key) ? 2 : 1;
            Write               result  = Write::kNone;
            bool                anySlot = false;
            for (int k = 0; k < nKeys; ++k)
            {
                const auto slotAddr = resolveSlot(keys[k]);
                if (!slotAddr)
                {
                    spdlog::info("TestBuildArray: species 0x{:08X} key 0x{:08X} SLOT-MISS (unresolved after recreate){}",
                                 sf, keys[k], k == 0 ? " -> left blue" : "");
                    continue;
                }
                anySlot = true;
                // IDEMPOTENT: never clear a slot that already holds markers — re-writing a complete species
                // was the clobber source (an emptied array on a loaded creature can be reconciled away).
                // Only the MISSING markers are appended; a fully-populated slot is left untouched.
                std::size_t added = 0;
                const auto  w     = writeSlot(slotAddr, markers, added);
                if (w == Write::kBuilt)
                    result = Write::kBuilt;
                else if (w == Write::kAppended && result == Write::kNone)
                    result = Write::kAppended;
                if (added)
                    spdlog::debug("TestBuildArray: 0x{:08X} key 0x{:08X} +{} of {} markers ({} actor, {} perk)",
                                  sf, keys[k], added, markers.size(), actorMark.size(), perkMark.size());
            }
            if (!anySlot)
                ++slotMiss;
            else if (result == Write::kBuilt)
                ++built;
            else if (result == Write::kAppended)
                ++appended;
            else
                ++alreadyComplete;
        }
        spdlog::info("TestBuildArray: planet 0x{:08X} kind={} -> {} built, {} upgraded (markers appended), {} already-complete, "
                     "{} slot-miss, {} marker-fallback, {} with perk markers ({} gating perks held)",
                     planetId, static_cast<std::int32_t>(speciesKind), built, appended, alreadyComplete, slotMiss,
                     fallbackUsed, perkSpecies, playerPerks.size());
        // Run the game's survey check (ID_97853) now the planet's +0x21/+0x08 state is written. Whether
        // survey-complete fires is decided by the ENGINE's totals, not by `built`: the old "only if a
        // slot was built from empty" rule skipped the event when every species already held markers
        // from a partial hand scan (M1), and fired it again on a complete planet whenever a raw-id
        // slot was created (M2). An already-complete planet is skipped inside NotifySurveyProgress.
        Engine::NotifySurveyProgress(planetId, surveyBefore, "SpeciesMarkers");
        return built + appended;
    }

    // Papyrus _SyncInstantScan() hands the "Instant Scan" toggle value here (fail-closed: an unresolved
    // toggle arrives as false). The toggle itself only sets our own flag (no game setting, no save
    // data — see Engine::SetInstantScan), so no run gate.
    // It also runs the old-save repair (Engine::TopUpInstantScannedSpecies), independent of the
    // toggle's value: this native is called after every save load, loading screen and Pause/Settings
    // close, which is when a save from an older version needs its one-scan counts raised. That part
    // writes the knowledge database, which is why this native is bound like the other database
    // writers (kEngineThread).
    bool SetInstantScan(std::monostate, bool enabled)
    {
        const bool ok = Engine::SetInstantScan(enabled);
        Engine::TopUpInstantScannedSpecies();
        return ok;
    }

    // PURE: Papyrus CompleteSurveyIfEnabled calls this when the Hand Scanner toggle reads off (or its
    // form did not resolve), so the scan hook stops dispatching for a short back-off (review L3). Only
    // touches our own atomic.
    void NoteHandScannerToggleOff(std::monostate)
    {
        Engine::g_handToggleOffUntilMs.store(Engine::SteadyNowMs() + Engine::kToggleOffBackoffMs,
                                             std::memory_order_release);
    }

    // Survey-mission exclusion list for the barren enumeration (review H2) — see g_excludedPlanetForms.
    // PURE: only our own vector + mutex.
    void ClearExcludedPlanets(std::monostate)
    {
        std::lock_guard lock(Engine::g_excludedMtx);
        Engine::g_excludedPlanetForms.clear();
    }

    void ExcludePlanet(std::monostate, RE::TESForm* planet)
    {
        if (!planet)
            return;
        const auto formId = planet->GetFormID();
        std::lock_guard lock(Engine::g_excludedMtx);
        auto& list = Engine::g_excludedPlanetForms;
        if (list.size() >= Engine::kMaxExcludedPlanets || std::find(list.begin(), list.end(), formId) != list.end())
            return;
        list.push_back(formId);
        spdlog::info("ExcludePlanet: planet form 0x{:08X} will be left out of this barren run (accepted survey "
                     "mission target)",
                     formId);
    }

    // True when the plugin-file galaxy data loaded well enough to classify barren vs living worlds
    // (review M6). The barren / galaxy commands refuse with a visible message when this is false —
    // sweeping with an empty species map would treat every living world as barren.
    bool IsGalaxyDataUsable(std::monostate)
    {
        const auto health = Esm::GetParseHealth();
        if (!health.Usable())
            spdlog::error("IsGalaxyDataUsable: NO — parse completed={}, base master {}, {}/{} plugin files read, "
                          "{} life planets",
                          health.completed, health.baseFailed ? "FAILED" : "ok", health.sourcesParsed,
                          health.sourcesTotal, health.planets);
        return health.Usable();
    }

    // Queue a deferred CompleteSurvey dispatch. The scan-hook path calls this
    // instead of running CompleteSurvey immediately, so PlaceAtMe doesn't race
    // with the active scanner UI. The poller picks up the flag, waits until
    // menusVisible == false + a grace period, then dispatches Papyrus CompleteSurvey.
    void QueueCompleteSurvey(std::monostate)
    {
        Engine::g_pendingCompleteSurvey.store(true, std::memory_order_release);
    }

    // Cancel any pending auto-complete-on-scan dispatch. A MANUAL completion command calls this at
    // its start so an explicit category command (e.g. CompletePlanet "traits") is NOT overridden by
    // a queued _AutoCompleteCurrentPlanet -> CompletePlanet("all") left over from an earlier real
    // scan (QA: 'CompletePlanet "traits" was ignored and "All" was completed instead' — the log
    // showed CompletePlanet[TRAITS] then the poller firing CompletePlanet[All] 271ms later). Only
    // the atomic flag is cleared (poller-thread-owned countdown resets itself when the flag is false).
    void CancelPendingAutoComplete(std::monostate)
    {
        Engine::g_pendingCompleteSurvey.store(false, std::memory_order_release);
        spdlog::info("CancelPendingAutoComplete: cleared pending auto-complete (manual command wins)");
    }

    // Issue #13 — re-entrancy gate acquire. Every long-running/chunked completion entry point (the
    // Papyrus wrappers around CompletePlanet/CompleteBarrenPlanets/CompleteLifePlanets/
    // CompleteAllPlanets, and the two scan-hook auto-complete dispatch targets) must acquire this
    // BEFORE touching the cross-frame sweep/life caches, and release it via EndRun on every exit.
    // asRunName names the command/path for diagnostics AND is recorded as the gate OWNER, so
    // reject/steal/mismatch logs can say who holds it. The gate is a single process-wide flag, not
    // per-name reentrant (a nested acquire under the SAME logical run must go through an ungated
    // *Core function instead — see CompleteAllPlanets calling _CompleteBarrenPlanetsCore/
    // _CompleteLifePlanetsCore directly).
    // Returns the run's GENERATION token (> 0) on success — the caller must hold it and pass it to
    // EndRun/IsRunActive — or 0 = REJECTED (another run is active and not stale; the caller must
    // bail out WITHOUT touching any cache). See the Engine::g_runActive block for why the
    // generation exists (the ABA-steal race) and the steal/cache-hygiene invariants.
    std::int32_t TryBeginRun(std::monostate, RE::BSFixedString runName)
    {
        const auto nowTicks = std::chrono::steady_clock::now().time_since_epoch().count();
        const char* nameRaw = runName.c_str();
        std::string name(nameRaw ? nameRaw : "?");
        if (name.size() > Engine::kMaxRunNameLen)
            name.resize(Engine::kMaxRunNameLen);

        std::lock_guard lock(Engine::g_runGateMtx);

        // Fresh acquire — bump the generation (never hand out 0/negative: 0 is the reject value).
        auto acquire = [&](const char* how) -> std::int32_t {
            if (++Engine::g_runGeneration <= 0)
                Engine::g_runGeneration = 1;  // int32 wrap paranoia — unreachable in practice
            Engine::g_runActive     = true;
            Engine::g_runStartTicks = nowTicks;
            Engine::g_runOwner      = name;
            spdlog::info("TryBeginRun: '{}' {} the completion-run gate (generation {})",
                         name, how, Engine::g_runGeneration);
            return Engine::g_runGeneration;
        };

        if (!Engine::g_runActive)
            return acquire("acquired");

        const auto elapsedSec = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::steady_clock::duration(nowTicks - Engine::g_runStartTicks))
                                     .count();

        // Already held — stuck-gate failsafe #1 (see the Engine::g_runActive block): a gate held
        // longer than kStuckRunTimeoutSec is presumed abandoned (a Papyrus run that died without
        // reaching its EndRun) rather than a genuinely long-running galaxy sweep, and we steal it
        // rather than bricking every completion command for the rest of the session. The generation
        // bump inside acquire() is what makes this safe even when the presumption is WRONG (the old
        // run was alive, e.g. AFK on the intro modal): its late EndRun/IsRunActive now mismatch.
        if (elapsedSec >= Engine::kStuckRunTimeoutSec)
        {
            spdlog::warn("TryBeginRun: '{}' STEALING the gate from '{}' (held {}s, older than the {}s "
                         "stuck-run bound) — presumed abandoned by a dead Papyrus run; if that run is "
                         "actually alive, its EndRun will generation-mismatch and be ignored",
                         name, Engine::g_runOwner, elapsedSec, Engine::kStuckRunTimeoutSec);
            return acquire("STOLE");
        }

        spdlog::info("TryBeginRun: '{}' REJECTED — '{}' has held the completion-run gate for {}s",
                     name, Engine::g_runOwner, elapsedSec);
        return 0;
    }

    // Release the re-entrancy gate — but ONLY if the caller's generation is still the current one
    // (PR #25 review: without this, a stolen-from run waking up late would release the NEW owner's
    // gate — the ABA race). A mismatch (gate stolen, or cleared by the session boundary) is a
    // logged WARN no-op naming owner vs caller. MUST be CPS_GUARDED_PURE (see Register): if a
    // native fault degrades the session mid-run, a RequiresEngine=true gate would no-op THIS call
    // too and leave the gate stuck for the rest of the session — defeating the whole point of a
    // release-on-every-exit-path design.
    void EndRun(std::monostate, std::int32_t generation, RE::BSFixedString runName)
    {
        const char* nameRaw = runName.c_str();
        std::string name(nameRaw ? nameRaw : "?");
        if (name.size() > Engine::kMaxRunNameLen)
            name.resize(Engine::kMaxRunNameLen);

        std::lock_guard lock(Engine::g_runGateMtx);
        if (!Engine::g_runActive)
        {
            spdlog::warn("EndRun: '{}' (generation {}) called but no run is active — gate already cleared "
                         "(session boundary, or this run's gate was stolen and the thief finished)",
                         name, generation);
            return;
        }
        if (generation != Engine::g_runGeneration)
        {
            spdlog::warn("EndRun: '{}' (generation {}) does NOT match the current holder '{}' (generation "
                         "{}) — this run's gate was stolen; NOT releasing the new owner's gate",
                         name, generation, Engine::g_runOwner, Engine::g_runGeneration);
            return;
        }
        Engine::g_runActive = false;
        Engine::g_runOwner.clear();
        spdlog::info("EndRun: '{}' released the completion-run gate (generation {})", name, generation);
    }

    // True while the gate is held by exactly this generation. The ungated *Core functions call this
    // at entry as a FAIL-CLOSED guard (PR #25 review): the Cores are global Papyrus functions and
    // therefore console-reachable via cgf, which would bypass the wrappers' gate — a Core must
    // refuse to run unless its caller actually holds the CURRENT gate. Also turns a stolen-from run
    // that wakes mid-body into a no-op if it re-checks. PURE — reads only our own gate state.
    bool IsRunActive(std::monostate, std::int32_t generation)
    {
        std::lock_guard lock(Engine::g_runGateMtx);
        return Engine::g_runActive && generation == Engine::g_runGeneration;
    }

    // Issue #12: whether the on-surface hand-scanner call-site hook (ScanHook, ID_52157 → ID_97853)
    // is actually armed this session. False when Hook::Install()'s sig-scan missed its target CALL (a
    // future game build reordered the outer function) or faulted — in which case the native hook that
    // is SUPPOSED to invoke Papyrus CompleteSurveyIfEnabled never fires at all, so this exists purely
    // as defense-in-depth / an honest status query (e.g. a future direct invocation of
    // CompleteSurveyIfEnabled without the hook armed) rather than something the normal play loop needs.
    bool IsHandScannerHookInstalled(std::monostate)
    {
        return Engine::g_handScannerHookInstalled.load(std::memory_order_acquire);
    }

    // Same as above for the star-map ("Orbital Scanner") call-site hook (StarMapScanHook, ID_52173 →
    // ID_97853), which drives Papyrus _GalaxyMapScanComplete.
    bool IsOrbitalScannerHookInstalled(std::monostate)
    {
        return Engine::g_orbitalScannerHookInstalled.load(std::memory_order_acquire);
    }

    // Return the FormID of the planet/moon the player last scanned on the star map (captured by the
    // galaxy-map scan hook). Papyrus _GalaxyMapScanComplete reads this to know which body to complete.
    // Returns 0 when nothing is pending or the scanned target wasn't a planet.
    std::int32_t GetGalaxyScanPlanetFormId(std::monostate)
    {
        return static_cast<std::int32_t>(Engine::g_galaxyScanPlanetFormId.load(std::memory_order_acquire));
    }

    // Queue a StarMap info-panel repaint. _GalaxyMapScanComplete calls this once it has completed the
    // scanned planet; the poller does the actual ID_93988 repaint next frame on the MAIN thread (UI
    // calls must not run on the Papyrus VM thread) so the panel shows 100% without a manual reselect.
    void QueueStarMapRefresh(std::monostate)
    {
        Engine::g_pendingStarMapRefresh.store(true, std::memory_order_release);
    }

    // Ensure a planet's knowledge entry exists (ref-free) so subsequent ref-free writes — resource
    // flags, attribute bits, species green — actually LAND. Drives the engine's own discover path
    // ID_102650 (creates the entry if missing via ID_52204, sets the surveyed bit, fires the Survey
    // Data slate, recurses moons). REQUIRED before completing a NEVER-VISITED planet: ResolvePlanetSubobj
    // is a pure lookup, so MarkSpeciesScannedForPlanet / SetPlanetAttributeBits silently no-op until the
    // entry is created here. Same call the galaxy sweep uses (proven safe at scale). Returns 1 on
    // success, 0 if the planet id didn't resolve.
    std::int32_t DiscoverPlanetEntry(std::monostate, RE::TESForm* planetForm)
    {
        if (!planetForm)
            return 0;
        const auto planetId = Engine::ReadPlanetId(planetForm);
        if (!planetId)
            return 0;
        // A planet with no prior knowledge entry is one we're scanning for the first time — bump the
        // "Planets Scanned" Statistic once (completing anything on a planet implies it was scanned).
        // Probe BEFORE the discover creates the entry; idempotent (the entry persists on re-run).
        // Skip the engine discover (which fires the survey-complete event) if we've already fully
        // completed this planet — re-firing would inflate the game's Planets Fully Surveyed stat.
        // Planets Scanned is NOT counted here: it's reconciled to >= Planets Fully Surveyed at command
        // end in Papyrus (Game.IncrementStat, see _ReconcilePlanetsScanned). Per-planet counting here
        // mis-counted moons (ScanCompletePlanet pre-creates their entries) and never covered the current
        // world, which CompletePlanet surveys without ever discovering.
        // Same guard as the barren sweep (review M2): a planet the GAME already counts at 100% is not
        // discovered again either, whatever our own record says — the discover's internal survey check
        // would send survey-complete a second time. This matters since "fully marked" became count-
        // based: a species finished by hand with fewer scans than the base requirement (perks), or
        // an older version's one-scan completion not yet repaired, no longer reads as fully marked here.
        // No knowledge entry -> totals unreadable -> not complete -> the discover runs (it creates it).
        if (!Engine::IsPlanetFullyMarked(planetId))
        {
            const auto totals = Engine::ReadSurveyTotals(planetId);
            if (totals.Complete())
                spdlog::info("DiscoverPlanetEntry: planet 0x{:08X} already at 100% by the game's own totals ({}/{}) "
                             "-> discover skipped, survey-complete not fired again",
                             planetId, totals.scanned, totals.total);
            else
                Engine::ScanCompletePlanet(0, planetId, 1);
        }
        spdlog::debug("DiscoverPlanetEntry: planet=0x{:08X} planetId=0x{:08X}",
                     planetForm->GetFormID(), planetId);
        return 1;
    }

    // RESOURCES category — pure. Runs the engine's per-planet aggregator (ID_1016657) and marks
    // the attribute bits + every NON-species tracked form (resources). Flora (FLOR) and fauna
    // (NPC_) are deliberately EXCLUDED (includeSpecies=false) so a "resources" completion never
    // touches species scan flags — species are greened only by the dedicated green path. Trait
    // keywords are skipped too (handled by MarkTraits). Fires the survey-complete event.
    std::int32_t MarkResourcesForPlanet(std::monostate, RE::TESForm* planetForm, std::int32_t delta)
    {
        if (!planetForm)
            return 0;
        const auto planetId = Engine::ReadPlanetId(planetForm);
        const auto d        = static_cast<std::uint8_t>(delta <= 0 ? Engine::kDefaultScanDelta : (delta > Engine::kMaxScanDelta ? Engine::kMaxScanDelta : delta));
        // Resources-only: attribute bits + resource scan flags + the survey-complete slate.
        // includeSpecies=false keeps flora/fauna out of the resources category (QA: "resources
        // touched species when it should not"). Write is idempotent; the survey-complete event fires
        // ONLY on first completion — re-firing on an already-complete planet inflates the game's
        // Planets Fully Surveyed stat (it is not deduped).
        const auto before = Engine::ReadSurveyTotals(planetId);  // the ENGINE's totals, pre-write
        const auto n      = Engine::WritePlanetSurveyState(planetId, d, /*includeSpecies=*/false);
        const auto fired  = Engine::NotifySurveyProgress(planetId, before, "Resources");
        spdlog::debug("MarkResourcesForPlanet: planet=0x{:08X} planetId=0x{:08X} delta={} -> marked={}{}",
                     planetForm->GetFormID(), planetId, d, n,
                     fired == Engine::SurveyNotify::kSkippedAlreadyComplete ? " (already complete, no re-fire)" : "");
        return n;
    }

    // Phase 1 ENUMERATE (issue #9): collect every barren PNDT formId into the native work list and
    // reset sweep/straggler/fault state. Does NOT discover or write any planet — the Papyrus drive
    // loop then calls SweepBarrenChunk across frames so the ~1798-planet work does not hitch one
    // frame. abWriteResources is accepted for call-site compatibility (chunks receive the flag).
    // Returns the barren work-list size (0 = nothing to do).
    std::int32_t CompleteAllPlanetsSurveyData(std::monostate, bool /*writeResources*/)
    {
        return Engine::EnumerateBarrenPlanetsForSweep();
    }

    // Phase 1 CHUNK (issue #9): process [aiStartIndex, aiStartIndex+aiCount) of the barren work list
    // with the same per-planet semantics as the former monolithic sweep (guard → discover → write →
    // post-check → conditional event → straggler/fault accounting). Fault streak SPANS chunks.
    // Returns slots advanced (>=0) for the Papyrus cursor, or -1 if the consecutive-fault cap
    // aborted (remaining planets already counted as notAttempted — break the loop).
    std::int32_t SweepBarrenChunk(std::monostate, std::int32_t startIndex, std::int32_t count, bool writeResources)
    {
        return Engine::SweepBarrenChunk(startIndex, count, writeResources);
    }

    // Attempted+succeeded count from the last Phase 1 (post-chunk). Replaces the old
    // CompleteAllPlanetsSurveyData return value for Papyrus "scanned" log lines.
    std::int32_t GetSweepCompletedCount(std::monostate)
    {
        return Engine::GetSweepCompletedCount();
    }

    // Index-based accessor over the planets the last sweep scan-completed, so the
    // Papyrus trait pass can re-resolve each as a Planet and mark its traits via
    // the original mod's proven GetKeywordTypeList(44) -> MarkTraitKnownForPlanet.
    std::int32_t GetSweepPlanetCount(std::monostate)
    {
        std::lock_guard lock(Engine::g_sweepMtx);
        return static_cast<std::int32_t>(Engine::g_sweepPlanetForms.size());
    }

    std::int32_t GetSweepPlanetFormIdAt(std::monostate, std::int32_t index)
    {
        std::lock_guard lock(Engine::g_sweepMtx);
        if (index < 0 || static_cast<std::size_t>(index) >= Engine::g_sweepPlanetForms.size())
            return 0;
        return static_cast<std::int32_t>(Engine::g_sweepPlanetForms[index]);
    }

    // Re-apply the attribute "known" bits + resource/species scan flags for one STRAGGLER planet
    // (the exact set Phase 1 recorded — issue #6), and fire its completion event iff the write just
    // brought it to fully-marked. The C++ sweep creates each planet's knowledge entry via ID_102650
    // ASYNCHRONOUSLY, so some entries aren't ready when Phase 1 writes in the same frame
    // (ResolvePlanetSubobj returns null -> the write no-op'd). The Papyrus retry passes call this per
    // straggler across later frames/seconds, by which point the deferred creates have flushed.
    // Transaction ordering (issue #8): write-before-event here too — the event fires ONLY on the
    // not-complete -> complete transition this call ("Planets Fully Surveyed" is NOT deduped, and
    // firing while the entry still isn't ready would be a pointless engine call; the retry pass that
    // finally lands the write fires it). Only barren bodies (no flora/fauna) reach this pass — the
    // sweep skips living worlds — so the default includeSpecies restamp marks no flora/fauna here.
    // Returns 1 when the planet reads fully marked after this call (also REMOVES it from the native
    // straggler list, so later retry passes skip it), 0 when it is still unresolved (entry not ready
    // — retry) or the form/planet didn't resolve. Fault-isolated: a caught fault returns 0 (the
    // planet stays queued for retry/report) instead of latching the global degraded flag — the
    // bounded Papyrus passes + ReportSweepFailures are the failure path; GuardedNative stays the
    // outer boundary for everything else.
    //
    // On the dropped "restamp every swept planet" safety net (review question): no net is lost.
    // The pre-#21 sweep had the SAME already-complete early-return before sweptForms.push_back, so
    // previously-complete planets were never in the finalize list either; and for planets Phase 1
    // completed in-frame the old restamp re-ran the identical WritePlanetSurveyState that had just
    // succeeded (their entry provably resolved — the post-write predicate requires it), so it could
    // never write anything new. A planet whose engine-% could disagree is exactly one failing
    // IsPlanetFullyMarked — which is in the straggler set and still gets restamped here.
    std::int32_t FinalizeSweptPlanet(std::monostate, std::int32_t formId)
    {
        const auto t0 = std::chrono::steady_clock::now();
        try
        {
            auto* form = RE::TESForm::LookupByID(static_cast<std::uint32_t>(formId));
            if (!form)
                return 0;
            const auto planetId = Engine::ReadPlanetId(form);
            if (!planetId)
                return 0;
            // `wasComplete` is captured BEFORE the write so the restamp can't hide a straggler from
            // its own completion event; `nowComplete` is the post-write re-check (same predicate
            // Phase 1 gates its in-frame fire on).
            const bool wasComplete = Engine::IsPlanetFullyMarked(planetId);
            const auto before      = Engine::ReadSurveyTotals(planetId);  // engine totals, pre-write
            // A straggler whose Phase 1 body faulted BEFORE its ScanCompletePlanet call has NO
            // knowledge entry at all — the restamp below would silently no-op through every retry
            // pass (unrecoverable this run). If the entry is still missing, run the same engine
            // discover/create Phase 1 uses (idempotent; its internal survey-notify fires at the
            // pre-write ~0% state so it cannot complete/reward — see the Phase 1 step-1 comment).
            // Write-before-event ordering is preserved: create -> write -> (maybe) event.
            if (!wasComplete)
            {
                const auto db = Engine::GetKnowledgeDB();
                if (!db || !Engine::ResolvePlanetSubobj(db, planetId))
                    Engine::ScanCompletePlanet(0, planetId, 1);
            }
            const auto marked      = Engine::WritePlanetSurveyState(planetId);
            const bool nowComplete = wasComplete || Engine::IsPlanetFullyMarked(planetId);
            // Bookkeeping BEFORE the notify: NotifySurveyProgress is the faultable engine call, and
            // if it threw after the state write we'd leave an already-COMPLETED planet queued as a
            // straggler (harmless restamps, but the failure report would name a completed planet).
            if (nowComplete)
            {
                std::lock_guard lock(Engine::g_sweepMtx);
                auto&           v = Engine::g_stragglerPlanetForms;
                v.erase(std::remove(v.begin(), v.end(), static_cast<std::uint32_t>(formId)), v.end());
            }
            if (!wasComplete && nowComplete)
                Engine::NotifySurveyProgress(planetId, before, "BarrenFinalize", /*quiet=*/true);
            {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
                std::lock_guard lock(Engine::g_sweepMtx);
                Engine::g_phase1.finalizeMs += ms;
                ++Engine::g_phase1.finalizeCalls;
            }
            spdlog::debug("FinalizeSweptPlanet: planetId=0x{:08X} wasComplete={} marked={} nowComplete={} fired={}",
                          planetId, wasComplete, marked, nowComplete, !wasComplete && nowComplete);
            return nowComplete ? 1 : 0;
        }
        catch (...)
        {
            {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
                std::lock_guard lock(Engine::g_sweepMtx);
                Engine::g_phase1.finalizeMs += ms;
                ++Engine::g_phase1.finalizeCalls;
            }
            spdlog::error("FinalizeSweptPlanet: caught fault finalizing formId=0x{:08X} — left unresolved for retry/report",
                          static_cast<std::uint32_t>(formId));
            return 0;
        }
    }

    // Accessors over the sweep's STRAGGLER set — the exact planets Phase 1 could not fully write
    // in-frame (async entry create pending, or the per-planet body faulted). Mirrors the
    // GetSweepPlanetCount/GetSweepPlanetFormIdAt pattern (same mutex). FinalizeSweptPlanet removes
    // a planet once it resolves, so the list SHRINKS across the Papyrus retry passes — iterate it
    // backwards (removal keeps earlier indices valid).
    std::int32_t GetStragglerCount(std::monostate)
    {
        std::lock_guard lock(Engine::g_sweepMtx);
        return static_cast<std::int32_t>(Engine::g_stragglerPlanetForms.size());
    }

    std::int32_t GetStragglerFormIdAt(std::monostate, std::int32_t index)
    {
        std::lock_guard lock(Engine::g_sweepMtx);
        if (index < 0 || static_cast<std::size_t>(index) >= Engine::g_stragglerPlanetForms.size())
            return 0;
        return static_cast<std::int32_t>(Engine::g_stragglerPlanetForms[index]);
    }

    // Barren planets the last sweep never attempted because the consecutive-fault cap aborted it
    // (0 on a healthy run). Surfaced separately from the straggler/failure counts — these planets
    // are in neither — so the popup can say "sweep aborted early: N worlds not attempted" instead
    // of under-reporting exactly when things went worst.
    std::int32_t GetSweepNotAttemptedCount(std::monostate)
    {
        return Engine::g_sweepNotAttempted.load(std::memory_order_acquire);
    }

    // Post-retry failure report (issue #6): walk the RESIDUAL straggler set (everything the bounded
    // finalize passes could not resolve) and count planets whose survey state still reads incomplete.
    // abLogErrors=true logs each at ERROR — formId (hex), planetId and the editor id when the engine
    // still has one (display names aren't reliably reachable for PNDT via CommonLibSF, and this is a
    // log line, not UI) — so "which planets failed" never hides behind an aggregate count. The caller
    // surfaces the returned count in the player-facing result popup. Pass abLogErrors=false to
    // re-read the count without duplicating the ERROR lines (the combined CompleteAllPlanets popup).
    // Bounded by the straggler list; every per-planet probe is fault-isolated.
    std::int32_t ReportSweepFailures(std::monostate, bool logErrors)
    {
        std::vector<std::uint32_t> residue;
        {
            std::lock_guard lock(Engine::g_sweepMtx);
            residue = Engine::g_stragglerPlanetForms;
        }
        int failures = 0;
        for (const auto fid : residue)
        {
            try
            {
                auto*      form     = RE::TESForm::LookupByID(fid);
                const auto planetId = Engine::ReadPlanetId(form);
                if (planetId && Engine::IsPlanetFullyMarked(planetId))
                    continue;  // resolved between the last retry pass and this report
                ++failures;
                if (logErrors)
                {
                    // Name the failure MODE, not just the planet — the four cases point at very
                    // different problems (missing form vs id read vs create-never-flushed vs a
                    // partial write with the entry present).
                    const char* reason = "knowledge entry exists but its survey state is still incomplete (partial write)";
                    if (!form)
                        reason = "form did not resolve (LookupByID returned null)";
                    else if (!planetId)
                        reason = "planet id did not resolve (planetForm+0x54 read 0)";
                    else
                    {
                        const auto db = Engine::GetKnowledgeDB();
                        if (!db || !Engine::ResolvePlanetSubobj(db, planetId))
                            reason = "knowledge entry was never created (async create never flushed)";
                    }
                    const char* edid = form ? form->GetFormEditorID() : nullptr;
                    spdlog::error("Sweep straggler UNRESOLVED after retries: formId=0x{:08X} planetId=0x{:08X} name='{}' — {}; this planet's survey stays incomplete this run (re-run the command, or scan it in-game)",
                                  fid, planetId, (edid && *edid) ? edid : "<unknown>", reason);
                }
            }
            catch (...)
            {
                ++failures;
                if (logErrors)
                    spdlog::error("Sweep straggler UNRESOLVED after retries: formId=0x{:08X} — faulted while probing its state", fid);
            }
        }
        // Finalize-pass timing (issue #9): once per resources-path ReportSweepFailures(true) so the
        // SFSE log shows mop-up compute cost separate from Phase 1 chunk total (excludes Papyrus Wait).
        if (logErrors)
        {
            std::lock_guard lock(Engine::g_sweepMtx);
            if (!Engine::g_phase1.finalizeLogged)
            {
                Engine::g_phase1.finalizeLogged = true;
                spdlog::info("CompleteAllPlanetsSurveyData: finalize pass {} calls, {} ms (FinalizeSweptPlanet compute; excludes Utility.Wait)",
                             Engine::g_phase1.finalizeCalls, Engine::g_phase1.finalizeMs);
            }
        }
        return failures;
    }

    // --- Parameterized completion-menu support (read-only; no writes) ---------------------------
    // Unique life-bearing planet ids. planetId == PNDT FormID (the +0x54 identity), so Papyrus can
    // resolve each back with Game.GetForm(planetId) as Planet. Built from the species->planets
    // inversion. The galaxy sweep (CompleteAllPlanetsSurveyData) deliberately skips living worlds,
    // so the parameterized CompleteLifePlanets command uses THIS list to reach their traits.
    static std::vector<std::uint32_t> g_lifePlanetCache;
    static std::mutex                 g_lifePlanetMtx;

    std::int32_t EnumerateLifePlanets(std::monostate)
    {
        std::lock_guard lock(g_lifePlanetMtx);
        g_lifePlanetCache.clear();
        for (const auto& [species, planets] : Engine::GetSpeciesToPlanets())
            g_lifePlanetCache.insert(g_lifePlanetCache.end(), planets.begin(), planets.end());
        std::sort(g_lifePlanetCache.begin(), g_lifePlanetCache.end());
        g_lifePlanetCache.erase(std::unique(g_lifePlanetCache.begin(), g_lifePlanetCache.end()),
                                g_lifePlanetCache.end());
        spdlog::info("EnumerateLifePlanets: {} unique life-bearing planets", g_lifePlanetCache.size());
        return static_cast<std::int32_t>(g_lifePlanetCache.size());
    }

    std::int32_t GetLifePlanetAt(std::monostate, std::int32_t index)
    {
        std::lock_guard lock(g_lifePlanetMtx);
        if (index < 0 || static_cast<std::size_t>(index) >= g_lifePlanetCache.size())
            return 0;
        return static_cast<std::int32_t>(g_lifePlanetCache[index]);
    }

    // Standalone barren enumerator (issue #16): the same Count/At pattern as the life list, backed
    // by the SAME classification the resources sweep uses (Engine::CollectBarrenPlanetForms), so a
    // traits-only barren run no longer has to drive CompleteAllPlanetsSurveyData + SweepBarrenChunk
    // just to populate g_sweepPlanetForms — it enumerates here and never touches the sweep caches.
    // Own cache + mutex: enumerating for a traits pass must not clobber an aborted sweep's failure
    // accounting (straggler/notAttempted reads that CompleteAllPlanets does afterwards).
    static std::vector<std::uint32_t> g_barrenListCache;
    static std::mutex                 g_barrenListMtx;

    std::int32_t EnumerateBarrenPlanets(std::monostate)
    {
        int  total         = 0;
        int  skippedLiving = 0;
        auto work          = Engine::CollectBarrenPlanetForms(total, skippedLiving);
        std::lock_guard lock(g_barrenListMtx);
        g_barrenListCache = std::move(work);
        spdlog::info("EnumerateBarrenPlanets: {} barren of {} PNDT ({} living skipped)",
                     g_barrenListCache.size(), total, skippedLiving);
        return static_cast<std::int32_t>(g_barrenListCache.size());
    }

    std::int32_t GetBarrenPlanetAt(std::monostate, std::int32_t index)
    {
        std::lock_guard lock(g_barrenListMtx);
        if (index < 0 || static_cast<std::size_t>(index) >= g_barrenListCache.size())
            return 0;
        return static_cast<std::int32_t>(g_barrenListCache[index]);
    }

    // SYSTEM scope (issue #16): every PNDT body sharing akPlanet's parent star, from the ESM-derived
    // planet->star map — no new engine offset, and offline-validated by test/ValidateMarkers.cpp
    // against Starfield.esm. Map KEYS are runtime planet FormIDs (multi-master remapped, so DLC
    // systems like Va'ruun'kai resolve exactly like the species lists); map VALUES are the engine's
    // own star ids — the id space the star's STDT DNAM carries (and the PNDT GNAM leads with), NOT
    // FormIDs, never remapped. Sol's star id is 0 and VALID — membership is map PRESENCE, never
    // "id != 0". Returns the member count (>= 1 on success: the anchor itself is a member), or 0
    // when akPlanet is null/unknown to the map (caller refuses).
    static std::vector<std::uint32_t> g_systemPlanetCache;
    static std::mutex                 g_systemPlanetMtx;

    std::int32_t EnumerateSystemPlanets(std::monostate, RE::TESForm* planetForm)
    {
        std::lock_guard lock(g_systemPlanetMtx);
        g_systemPlanetCache.clear();
        if (!planetForm)
        {
            spdlog::warn("EnumerateSystemPlanets: null planet form");
            return 0;
        }
        const auto  fid   = planetForm->GetFormID();
        const auto& stars = Esm::GetPlanetStarIds();
        const auto  it    = stars.find(fid);
        if (it == stars.end())
        {
            spdlog::warn("EnumerateSystemPlanets: planet formId=0x{:08X} has no star id in the ESM map — cannot resolve its system", fid);
            return 0;
        }
        const auto starId = it->second;
        for (const auto& [planetFid, sid] : stars)
            if (sid == starId)
                g_systemPlanetCache.push_back(planetFid);
        std::sort(g_systemPlanetCache.begin(), g_systemPlanetCache.end());
        spdlog::info("EnumerateSystemPlanets: {} bodies share star id {} (anchor formId=0x{:08X})",
                     g_systemPlanetCache.size(), starId, fid);
        return static_cast<std::int32_t>(g_systemPlanetCache.size());
    }

    std::int32_t GetSystemPlanetAt(std::monostate, std::int32_t index)
    {
        std::lock_guard lock(g_systemPlanetMtx);
        if (index < 0 || static_cast<std::size_t>(index) >= g_systemPlanetCache.size())
            return 0;
        return static_cast<std::int32_t>(g_systemPlanetCache[index]);
    }

    // Case-insensitive: does the comma-list `csv` contain whole token `token` (or the dedicated token "all")?
    // Lets Papyrus parse a "resources,traits,fauna,flora" category string — base Papyrus has no split.
    bool CategoryEnabled(std::monostate, RE::BSFixedString csv, RE::BSFixedString token)
    {
        const auto lower = [](std::string s) {
            for (auto& c : s)
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c + 32);
            return s;
        };
        const auto trim = [](std::string& s) {
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
                s.erase(s.begin());
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
                s.pop_back();
        };

        const std::string list = lower((csv.c_str() != nullptr) ? csv.c_str() : "");
        const std::string want = lower((token.c_str() != nullptr) ? token.c_str() : "");

        std::string piece;
        for (std::size_t i = 0; i <= list.size(); ++i)
        {
            const char ch = (i < list.size()) ? list[i] : ',';
            if (ch == ',')
            {
                trim(piece);
                if (!piece.empty())
                {
                    if (piece == "all")
                        return true;
                    if (!want.empty() && piece == want)
                        return true;
                }
                piece.clear();
            }
            else
                piece += ch;
        }
        return false;
    }

    // Validate a category CSV: true IFF every comma-separated token is a recognized option AND at least
    // one token is present. A typo ("res", "creature", "resource") or an empty/blank string returns
    // false, so a command can no-op cleanly instead of silently doing nothing-but-looking-like-it-ran.
    bool CategoriesValid(std::monostate, RE::BSFixedString csv)
    {
        const auto lower = [](std::string s) {
            for (auto& c : s)
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c + 32);
            return s;
        };
        const auto trim = [](std::string& s) {
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
                s.erase(s.begin());
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
                s.pop_back();
        };

        const std::string list = lower((csv.c_str() != nullptr) ? csv.c_str() : "");
        bool              any  = false;
        std::string       piece;
        for (std::size_t i = 0; i <= list.size(); ++i)
        {
            const char ch = (i < list.size()) ? list[i] : ',';
            if (ch == ',')
            {
                trim(piece);
                if (!piece.empty())
                {
                    if (piece != "all" && piece != "resources" && piece != "traits" && piece != "fauna" &&
                        piece != "flora" && piece != "species" && piece != "creatures")
                        return false;  // an unrecognized token -> the whole CSV is invalid
                    any = true;
                }
                piece.clear();
            }
            else
                piece += ch;
        }
        return any;  // true only when >=1 token AND none unrecognized
    }

    void Register()
    {
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm)
        {
            spdlog::error("Failed to get VM singleton");
            return;
        }
        auto* ivm = static_cast<RE::BSScript::IVirtualMachine*>(vm);

        // THREADING (review M5). The game binds its own knowledge-database writers — Planet.SetTraitKnown
        // (-> ID_52155) and ObjectReference.SetScanned (-> ID_52157) — as NOT callable from tasklets
        // (verified at their bind sites: no SetCallableFromTasklets call), so the VM runs them at its
        // sync point instead of on a Papyrus tasklet thread. Every native of ours used to be bound
        // tasklet-callable, which put our direct database writes on script worker threads, where the
        // game never writes it. kEngineThread binds the natives that touch engine state (knowledge DB,
        // form map, game settings) exactly like the vanilla writers; kAnyThread stays on the natives
        // that only touch OUR OWN state (logging, the run gate, index accessors over our caches), which
        // sit in hot Papyrus loops and are internally synchronized.
        // Evidence in the log: the pattern prints [thread id]; engine-thread natives' lines should carry
        // the same id as the poller's lines (e.g. "Re-bound Papyrus natives ...").
        static const std::optional<bool> kEngineThread {false};
        static const std::optional<bool> kAnyThread {true};

        // DebugLog / DebugLogError / CategoryEnabled / CategoriesValid are PURE (string parse /
        // logging, no engine pointers) — bound un-gated so a DEGRADED session (fault latch) still
        // parses categories and reports failures honestly. (When offsets are invalid, Register is
        // never called at all — nothing is bound.)
        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "DebugLog"sv, CPS_GUARDED_PURE(DebugLog), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "DebugLogError"sv, CPS_GUARDED_PURE(DebugLogError), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "IsDebugBuild"sv, CPS_GUARDED_PURE(IsDebugBuild), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "MarkTraitKnownForPlanet"sv, CPS_GUARDED(MarkTraitKnownForPlanet),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "TestDirectGreen"sv, CPS_GUARDED(TestDirectGreen),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "TestBuildArray"sv, CPS_GUARDED(TestBuildArray),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "SetInstantScan"sv, CPS_GUARDED(SetInstantScan),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "MarkResourcesForPlanet"sv, CPS_GUARDED(MarkResourcesForPlanet),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "DiscoverPlanetEntry"sv, CPS_GUARDED(DiscoverPlanetEntry),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "EnumerateLifePlanets"sv, CPS_GUARDED(EnumerateLifePlanets),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetLifePlanetFormIdAt"sv, CPS_GUARDED(GetLifePlanetAt),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "EnumerateBarrenPlanets"sv, CPS_GUARDED(EnumerateBarrenPlanets),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetBarrenPlanetFormIdAt"sv, CPS_GUARDED(GetBarrenPlanetAt),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "EnumerateSystemPlanets"sv, CPS_GUARDED(EnumerateSystemPlanets),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetSystemPlanetFormIdAt"sv, CPS_GUARDED(GetSystemPlanetAt),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "CategoryEnabled"sv, CPS_GUARDED_PURE(CategoryEnabled),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "CategoriesValid"sv, CPS_GUARDED_PURE(CategoriesValid),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "QueueCompleteSurvey"sv, CPS_GUARDED(QueueCompleteSurvey), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "CancelPendingAutoComplete"sv, CPS_GUARDED(CancelPendingAutoComplete), kAnyThread, false);

        // PURE: only our own atomic (the scan hook's toggle-off back-off).
        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "NoteHandScannerToggleOff"sv, CPS_GUARDED_PURE(NoteHandScannerToggleOff), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "IsGalaxyDataUsable"sv, CPS_GUARDED(IsGalaxyDataUsable), kAnyThread, false);

        // H2: the barren run's survey-mission exclusion list. Clear is PURE (own vector); Exclude reads
        // one form id off the passed form.
        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "ClearExcludedPlanets"sv, CPS_GUARDED_PURE(ClearExcludedPlanets), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "ExcludePlanet"sv, CPS_GUARDED(ExcludePlanet), kAnyThread, false);

        // PURE (issue #13): TryBeginRun/EndRun/IsRunActive only touch our own gate state — no engine
        // pointers — and EndRun in particular MUST stay callable in a DEGRADED session (see its
        // comment) or a fault mid-run would leave the re-entrancy gate stuck for the whole session.
        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "TryBeginRun"sv, CPS_GUARDED_PURE(TryBeginRun), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "EndRun"sv, CPS_GUARDED_PURE(EndRun), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "IsRunActive"sv, CPS_GUARDED_PURE(IsRunActive), kAnyThread, false);

        // PURE (issue #12 review): these only read our own atomics — no engine pointers — and they
        // report hook status, so they must answer honestly even in a DEGRADED session. CPS_GUARDED
        // would return false when g_degraded latches, which Papyrus would mis-attribute to a
        // sig-scan miss.
        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "IsHandScannerHookInstalled"sv, CPS_GUARDED_PURE(IsHandScannerHookInstalled), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "IsOrbitalScannerHookInstalled"sv, CPS_GUARDED_PURE(IsOrbitalScannerHookInstalled), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetGalaxyScanPlanetFormId"sv, CPS_GUARDED(GetGalaxyScanPlanetFormId), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "QueueStarMapRefresh"sv, CPS_GUARDED(QueueStarMapRefresh), kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "CompleteAllPlanetsSurveyData"sv, CPS_GUARDED(CompleteAllPlanetsSurveyData),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "SweepBarrenChunk"sv, CPS_GUARDED(SweepBarrenChunk),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetSweepCompletedCount"sv, CPS_GUARDED(GetSweepCompletedCount),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetSweepPlanetCount"sv, CPS_GUARDED(GetSweepPlanetCount),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetSweepPlanetFormIdAt"sv, CPS_GUARDED(GetSweepPlanetFormIdAt),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "FinalizeSweptPlanet"sv, CPS_GUARDED(FinalizeSweptPlanet),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetStragglerCount"sv, CPS_GUARDED(GetStragglerCount),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetStragglerFormIdAt"sv, CPS_GUARDED(GetStragglerFormIdAt),
            kAnyThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "ReportSweepFailures"sv, CPS_GUARDED(ReportSweepFailures),
            kEngineThread, false);

        ivm->BindNativeMethod(
            "CompletePlanetSurveyNative"sv, "GetSweepNotAttemptedCount"sv, CPS_GUARDED(GetSweepNotAttemptedCount),
            kAnyThread, false);

        spdlog::info("Native threading: knowledge-database / form-map / game-setting natives bound NOT "
                     "tasklet-callable (like the game's own SetTraitKnown / SetScanned); own-state natives stay "
                     "tasklet-callable. This line is logged from the binding thread.");
        spdlog::info("Bound Papyrus natives: DebugLog, DebugLogError, IsDebugBuild, MarkTraitKnownForPlanet, TestDirectGreen, TestBuildArray, SetInstantScan, "
                     "MarkResourcesForPlanet, DiscoverPlanetEntry, EnumerateLifePlanets, GetLifePlanetFormIdAt, "
                     "EnumerateBarrenPlanets, GetBarrenPlanetFormIdAt, EnumerateSystemPlanets, GetSystemPlanetFormIdAt, "
                     "CategoryEnabled, CategoriesValid, QueueCompleteSurvey, CancelPendingAutoComplete, "
                     "NoteHandScannerToggleOff, IsGalaxyDataUsable, ClearExcludedPlanets, ExcludePlanet, "
                     "TryBeginRun, EndRun, IsRunActive, "
                     "IsHandScannerHookInstalled, IsOrbitalScannerHookInstalled, "
                     "GetGalaxyScanPlanetFormId, QueueStarMapRefresh, "
                     "CompleteAllPlanetsSurveyData, SweepBarrenChunk, GetSweepCompletedCount, "
                     "GetSweepPlanetCount, GetSweepPlanetFormIdAt, FinalizeSweptPlanet, "
                     "GetStragglerCount, GetStragglerFormIdAt, ReportSweepFailures, GetSweepNotAttemptedCount");
    }

#undef CPS_GUARDED
#undef CPS_GUARDED_PURE
}  // namespace Papyrus

namespace Hook
{
    // Dispatch a zero-argument static Papyrus call. Shared by the scan hook and
    // the per-frame poller — both call CompletePlanetSurveyQuest functions.
    void DispatchPapyrusStatic(const char* functionName)
    {
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!vm)
            return;
        auto* ivm = static_cast<RE::BSScript::IVirtualMachine*>(vm);

        using VarArray = RE::BSScrapArray<RE::BSScript::Variable>;
        static const std::function<bool(VarArray&)> kNoArgs = [](VarArray&) -> bool { return true; };
        static const RE::BSFixedString              kScriptName {"CompletePlanetSurveyQuest"};
        static const RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> kNoCallback;

        const RE::BSFixedString fnName {functionName};
        ivm->DispatchStaticCall(kScriptName, fnName, kNoArgs, kNoCallback, 0);
    }

    // Intercept the survey-completion check (ID_97853) when called from within
    // the species-scan progress updater (ID_52157).
    //
    // ID_52157 is reached for every successful biome species scan regardless of path:
    //   flora:  ID_83008 → ID_83038 → (local_res8[0] != 0) → ID_52157
    //   fauna:  ID_83008 → ID_52160 → ID_52157
    // Hooking the CALL site of ID_97853 inside ID_52157 therefore covers the
    // player's E-key scan, Papyrus SetScanned, and any other caller.
    //
    // We use write_call<5> at the CALL SITE (not write_jmp at a function start).
    // write_call5 reads the existing E8 rel32 instruction to decode the original
    // function address as `func` — correct and non-crashing, unlike write_jmp5
    // which would read garbage prologue bytes as a fake JMP target.
    struct ScanHook
    {
        using fn_t = void (*)(void*);  // ID_97853: void(undefined4* ctx)

        static void thunk(void* ctx)
        {
            func(ctx);  // call original SurveyCheckNotify (ID_97853)
            if (!Engine::g_offsetsValid.load(std::memory_order_acquire))
                return;  // feature disabled (bad offsets) — pass through, queue nothing
            // Toggle recently read as off -> skip the per-scan-tick Papyrus dispatch (review L3).
            const auto offUntil = Engine::g_handToggleOffUntilMs.load(std::memory_order_acquire);
            if (offUntil != 0 && Engine::SteadyNowMs() < offUntil)
                return;
            DispatchPapyrusStatic("CompleteSurveyIfEnabled");
        }

        static inline fn_t func = nullptr;
    };

    // Star-map scan-level notify (ID_52173 → ID_97853).
    //
    // ID_52173 is the engine "scan level increased" writer. It stamps SurveyChangeReason == 0xc
    // (ScanLevelChanged) and calls ID_97853. Callers include star-map handlers ID_94004/ID_94011
    // AND other ship/land paths (ID_52215, ID_89339, ID_102690, …). ctx layout:
    // {u32 planetId@0x00, f32 pct@0x04, u8 reason@0x08, u8 flag@0x09}.
    //
    // Orbital Scanner product rule (player requirement):
    //   COMPLETE only when GalaxyStarMapMenu is open AND ScanLevelChanged fires (star-map Scan).
    //   SKIP when the map is closed / LoadingMenu is up (land animation, system jump, etc.).
    //
    // Implementation: hook ID_97853 inside ID_52173; gate with ShouldQueueOrbitalFromScanLevelChanged()
    // at CAPTURE time, and re-check GalaxyStarMapMenu at POLLER DISPATCH time (if the player hit
    // Land and the map closed during the ~0.5s grace, cancel the pending complete).
    // Papyrus still honours GPOF 0x80D. Hand Scanner + console Complete* are independent.
    // (RE: re/ghidra/output/starmap-scan-{decomp,xrefs}-2026-07-11.txt; menu name GalaxyStarMapMenu.)
    constexpr std::size_t  kSurveyCtxReasonOffset = RE::BGSPlanet::kSurveyNotifyReasonOffset;
    constexpr std::uint8_t kSurveyReasonScanLevelChanged =
        static_cast<std::uint8_t>(RE::BGSPlanet::SurveyChangeReason::kScanLevelChanged);
    // ScanLevelWriter → CheckNotify call is at outer+0x144 — inside the default 0x400 window, but name it.
    constexpr std::size_t kStarMapScanSearchWindow = 0x200;

    // Star-map scan-level write → optional full-planet complete (Orbital Scanner toggle), gated.
    struct StarMapScanHook
    {
        using fn_t = void (*)(void*);  // ID_97853: void(u32* ctx)

        static void thunk(void* ctx)
        {
            func(ctx);  // call original SurveyCheckNotify (ID_97853) first
            if (!ctx || !Engine::g_offsetsValid.load(std::memory_order_acquire))
                return;
            const auto* c        = reinterpret_cast<const std::uint8_t*>(ctx);
            const auto  planetId = *reinterpret_cast<const std::uint32_t*>(c);
            const auto  reason   = *(c + kSurveyCtxReasonOffset);
            spdlog::debug("StarMapScanHook: reason={} planetId=0x{:08X}", reason, planetId);
            if (reason != kSurveyReasonScanLevelChanged || planetId == 0)
                return;
            // Gate 1 (capture): star map must be open; load/land transitions must not.
            if (!Engine::ShouldQueueOrbitalFromScanLevelChanged())
            {
                spdlog::info("StarMapScanHook: ScanLevelChanged planetId=0x{:08X} ignored (GalaxyStarMapMenu closed or LoadingMenu open — land/load, not map Scan)",
                             planetId);
                return;
            }
            Engine::g_galaxyScanPlanetFormId.store(planetId, std::memory_order_release);
            Engine::g_pendingGalaxyScan.store(true, std::memory_order_release);
            spdlog::info("StarMapScanHook: ScanLevelChanged planetId=0x{:08X} with GalaxyStarMapMenu open — Orbital completion queued",
                         planetId);
        }

        static inline fn_t func = nullptr;
    };

    // Capture the live StarMap panel state whenever the info panel naturally repaints — i.e. the scan
    // handler ID_94011's own call to ID_93988(controller, planetId) (the panel-populate routine). We
    // stash BOTH args (the panel controller and the displayed planet id) so RefreshStarMapPanelIfOpen
    // can re-issue the identical call after our deferred completion, repainting the panel to 100% in
    // place. Pure capture + pass-through — touches only the args, so it's safe on the UI thread.
    struct StarMapRefreshCaptureHook
    {
        using fn_t = void (*)(void*, std::uint32_t);  // ID_93988(controller, planetId)

        static void thunk(void* controller, std::uint32_t planetId)
        {
            Engine::g_starMapMenu.store(controller, std::memory_order_release);
            Engine::g_starMapPanelPlanet.store(planetId, std::memory_order_release);
            func(controller, planetId);  // call original panel-populate (ID_93988)
        }

        static inline fn_t func = nullptr;
    };

    // 1 KiB is larger than ID_52157's body; bigger than any real function we'd
    // ever want to hook a single CALL within.
    constexpr std::size_t kScanHookSearchWindow = 0x400;

    // Scan the first `scan_limit` bytes of `outer` for an E8 rel32 CALL whose
    // resolved absolute target equals `inner`.  Returns the address of that CALL
    // instruction, or 0 if not found.
    static std::uintptr_t FindCallSite(std::uintptr_t outer,
                                       std::uintptr_t inner,
                                       std::size_t    scan_limit = kScanHookSearchWindow)
    {
        for (std::size_t i = 0; i < scan_limit; ++i)
        {
            const auto* p = reinterpret_cast<const std::uint8_t*>(outer + i);
            if (*p == Engine::kX86CallOpcode)
            {
                const auto disp        = *reinterpret_cast<const std::int32_t*>(p + 1);
                const auto call_target = static_cast<std::uintptr_t>(static_cast<std::int64_t>(outer + i + Engine::kX86CallInsnLength) + disp);
                if (call_target == inner)
                {
                    return outer + i;
                }
            }
        }
        return 0;
    }

    // ============================================================
    // Instant Scan hook — the CALL to the per-scan writer (ID_52158) inside ID_52157.
    // ============================================================
    // ID_52157 builds a small ctx on its stack {planet id, species id, delta = 1, ...}, enters the
    // knowledge database's shared scope and calls ID_52158(ctx, scope), which adds `delta` to the
    // species' scan count and derives everything else from the new count. Raising that one byte
    // before the call makes a single real scan count as the full requirement, with every side effect
    // produced by the game itself. See Engine::BoostScanDeltaForInstantScan. Same write_call<5>
    // call-site technique as ScanHook; the original is ALWAYS called.
    struct InstantScanHook
    {
        using fn_t = void (*)(void*, void*);  // ID_52158: void(ctx*, dbScope*)

        static void thunk(void* ctx, void* scope)
        {
            if (Engine::g_offsetsValid.load(std::memory_order_acquire))
                Engine::BoostScanDeltaForInstantScan(ctx);  // noexcept; no-op unless the toggle is on
            func(ctx, scope);
        }

        static inline fn_t func = nullptr;
    };

    void InstallInstantScanHook()
    {
        try
        {
            const auto outer = Engine::CriticalAddress(Engine::Ids::Idx::ProgressUpdater);    // ID_52157
            const auto inner = Engine::CriticalAddress(Engine::Ids::Idx::SpeciesScanWriter);  // ID_52158

            const auto call_site = FindCallSite(outer, inner);
            if (!call_site)
            {
                // Scoped failure: g_instantScanHookInstalled stays false, SetInstantScan reports the
                // setting as unavailable and hand scanning stays vanilla. Nothing else is affected.
                spdlog::error("InstantScanHook: CALL to ID_52158 not found inside ID_52157 — hook skipped, Instant Scan disabled");
                Engine::NotifyHookMissing("Instant Scan");
                return;
            }

            InstantScanHook::func = reinterpret_cast<InstantScanHook::fn_t>(
                REL::GetTrampoline().write_call<5>(call_site, reinterpret_cast<std::uintptr_t>(InstantScanHook::thunk)));
            Engine::g_instantScanHookInstalled.store(true, std::memory_order_release);

            spdlog::info("InstantScanHook: installed at call-site 0x{:016X} (ID_52157 → ID_52158)", call_site);
        }
        catch (...)
        {
            spdlog::error("InstantScanHook: caught fault during install — Instant Scan disabled");
            Engine::NotifyHookMissing("Instant Scan");
        }
    }

    void Install()
    {
        // Whole body fault-guarded (/EHa): a bad probe RVA would make the FindCallSite byte scan read
        // unmapped memory, and the caller (MessageCallback) is noexcept — catch, log, and skip the
        // hook (auto-complete-on-scan degrades; nothing is half-armed because ScanHook::func is only
        // set by a successful write_call).
        try
        {
            // Addresses come from the verified probe table (CriticalAddress), NOT REL::ID — a REL::ID
            // on a stale versionlib would REX::FAIL (TerminateProcess). Same for the installers below.
            const auto outer = Engine::CriticalAddress(Engine::Ids::Idx::ProgressUpdater);      // ID_52157 planet-progress updater
            const auto inner = Engine::CriticalAddress(Engine::Ids::Idx::SurveyCheckNotify);  // ID_97853 survey check/notify

            const auto call_site = FindCallSite(outer, inner);
            if (!call_site)
            {
                // Sig-scan miss (issue #12): log + a player-visible notice, SCOPED to this one hook —
                // g_handScannerHookInstalled stays false (its default), CompleteSurveyIfEnabled reads
                // that and no-ops sanely instead of silently doing nothing with no signal anywhere.
                spdlog::error("ScanHook: CALL to ID_97853 not found inside ID_52157 — hook skipped, hand-scanner auto-complete disabled");
                Engine::NotifyHookMissing("Hand Scanner");
                return;
            }

            ScanHook::func = reinterpret_cast<ScanHook::fn_t>(
                REL::GetTrampoline().write_call<5>(call_site, reinterpret_cast<std::uintptr_t>(ScanHook::thunk)));
            Engine::g_handScannerHookInstalled.store(true, std::memory_order_release);

            spdlog::info("ScanHook: installed at call-site 0x{:016X} (ID_52157 → ID_97853)", call_site);
        }
        catch (...)
        {
            spdlog::error("ScanHook: caught fault during install — hand-scanner auto-complete disabled");
            Engine::NotifyHookMissing("Hand Scanner");
        }
    }

    // Install the star-map scan hook: patch the ID_97853 CALL inside ID_52173 (the scan-level
    // writer that ID_94004/ID_94011 drive when you press Scan on the star map) so scanning a planet
    // from the galaxy map triggers our completion. Separate call site from ScanHook's (which lives in
    // ID_52157, the on-surface path), so the two coexist.
    void InstallStarMapScanHook()
    {
        try  // fault-guarded like Install() — log + skip, never fault the noexcept message callback
        {
            const auto outer = Engine::CriticalAddress(Engine::Ids::Idx::ScanLevelWriter);  // ID_52173 scan-level survey writer (space scan)
            const auto inner = Engine::CriticalAddress(Engine::Ids::Idx::SurveyCheckNotify);     // ID_97853 survey check/notify

            const auto call_site = FindCallSite(outer, inner, kStarMapScanSearchWindow);
            if (!call_site)
            {
                // Sig-scan miss (issue #12): scoped notice, same shape as ScanHook's above.
                // g_orbitalScannerHookInstalled stays false so _GalaxyMapScanComplete can no-op sanely.
                spdlog::error("StarMapScanHook: CALL to ID_97853 not found inside ID_52173 — galaxy-map scan hook skipped, orbital-scanner auto-complete disabled");
                Engine::NotifyHookMissing("Orbital Scanner");
                return;
            }

            StarMapScanHook::func = reinterpret_cast<StarMapScanHook::fn_t>(
                REL::GetTrampoline().write_call<5>(call_site, reinterpret_cast<std::uintptr_t>(StarMapScanHook::thunk)));
            Engine::g_orbitalScannerHookInstalled.store(true, std::memory_order_release);

            spdlog::info("StarMapScanHook: installed at call-site 0x{:016X} (ID_52173 → ID_97853)", call_site);
        }
        catch (...)
        {
            spdlog::error("StarMapScanHook: caught fault during install — galaxy-map scan auto-complete disabled");
            Engine::NotifyHookMissing("Orbital Scanner");
        }
    }

    // Install the panel-refresh capture hook: patch ID_94011's CALL to ID_93988 so we stash the live
    // StarMap menu pointer on every natural repaint. Lets us re-invoke ID_93988 after our completion
    // (via RefreshStarMapPanelIfOpen) to repaint the info panel to 100% without a manual reselect.
    //
    // Sig-scan-miss policy (issue #12): COSMETIC and FAIL-OPEN, unlike ScanHook/StarMapScanHook above.
    // A miss here does not disable the Orbital Scanner feature itself — the completion still happens
    // (StarMapScanHook is independent); only the in-place info-panel repaint is lost, and the panel
    // still shows the correct 100% after a manual deselect/reselect or a menu reopen. So this stays
    // log-only (ERROR, no player popup) — a player-visible notice for a missed repaint would overstate
    // the impact and needlessly worry them about a feature that still works.
    void InstallStarMapRefreshHook()
    {
        try  // fault-guarded like Install() — log + skip, never fault the noexcept message callback
        {
            const auto outer = Engine::CriticalAddress(Engine::Ids::Idx::StarMapScanHandler);  // ID_94011 star-map scan handler
            const auto inner = Engine::CriticalAddress(Engine::Ids::Idx::RefreshStarMapPanelData);  // ID_93988 selected-planet panel populate

            const auto call_site = FindCallSite(outer, inner, kScanHookSearchWindow);
            if (!call_site)
            {
                spdlog::error("StarMapRefreshCaptureHook: CALL to ID_93988 not found inside ID_94011 — panel refresh disabled (cosmetic only; completion itself is unaffected)");
                return;
            }

            StarMapRefreshCaptureHook::func = reinterpret_cast<StarMapRefreshCaptureHook::fn_t>(
                REL::GetTrampoline().write_call<5>(call_site, reinterpret_cast<std::uintptr_t>(StarMapRefreshCaptureHook::thunk)));

            spdlog::info("StarMapRefreshCaptureHook: installed at call-site 0x{:016X} (ID_94011 → ID_93988)", call_site);
        }
        catch (...)
        {
            spdlog::error("StarMapRefreshCaptureHook: caught fault during install — star-map panel repaint disabled");
        }
    }

    // Per-frame poll: waits for the pending CompleteSurvey flag + scanner menu closed,
    // then dispatches the deferred Papyrus CompleteSurvey from a clean (non-scanner) state.
    //
    // History: tried event sink on UI's BSTEventSource<MenuOpenCloseEvent>.
    // CommonLibSF's shared REL::ID(123821) for BSTEventSource::RegisterSink
    // doesn't line up with the MenuOpenCloseEvent specialization on 1.16.236.0–1.16.244.0
    // and crashes DLL init. Polling via SFSE's permanent-task is the pragmatic
    // alternative — runs every frame, but the hot path is a single atomic load
    // that returns false 99.9% of the time.
    //
    // Safety gate combines two signals:
    //   1. menusVisible == false (no menus open right now)
    //   2. at least kScannerDismissGraceFrames have elapsed since the flag was
    //      set (defensive: scanner animation may persist beyond menu close)
    constexpr int kScannerDismissGraceFrames = 30;  // ~0.5s at 60fps

    void InstallScanSweepPoller()
    {
        auto* task = SFSE::GetTaskInterface();
        if (!task) {
            spdlog::error("InstallScanSweepPoller: no task interface");
            return;
        }
        task->AddPermanentTask([]() {
            auto* ui = RE::UI::GetSingleton();
            const bool menusOpen = ui && ui->menusVisible;

            // Gate helper: advance countdown while menus are open/just closed.
            // Returns true once safe to proceed (countdown elapsed + menus closed).
            auto readyToFire = [&](int& countdown) -> bool {
                if (countdown == 0) {
                    countdown = kScannerDismissGraceFrames;
                    return false;
                }
                if (menusOpen) {
                    countdown = kScannerDismissGraceFrames;
                    return false;
                }
                return --countdown <= 0;
            };

            // === Pending CompleteSurvey dispatch ===
            // Scan hook sets this via QueueCompleteSurvey (Papyrus). We dispatch
            // Papyrus CompleteSurvey from here, well after the scanner UI has
            // closed, so PlaceAtMe doesn't race with the active scanner.
            if (Engine::g_pendingCompleteSurvey.load(std::memory_order_acquire)) {
                if (readyToFire(Engine::g_completeSurveyCountdown)) {
                    if (Engine::g_pendingCompleteSurvey.exchange(false, std::memory_order_acq_rel)) {
                        DispatchPapyrusStatic("_AutoCompleteCurrentPlanet");
                        spdlog::info("Poller: dispatched _AutoCompleteCurrentPlanet (scanner closed)");
                    }
                }
            }
            else {
                Engine::g_completeSurveyCountdown = 0;
            }

            // === Pending galaxy-map scan dispatch ===
            // StarMapScanHook sets this on gated ScanLevelChanged. Ref-free — short frame grace,
            // then re-check GalaxyStarMapMenu (if the player started landing and the map closed
            // during the grace, drop the queue). Papyrus _GalaxyMapScanComplete honours GPOF 0x80D.
            if (Engine::g_pendingGalaxyScan.load(std::memory_order_acquire)) {
                if (Engine::g_galaxyScanCountdown == 0) {
                    Engine::g_galaxyScanCountdown = kScannerDismissGraceFrames;
                }
                else if (--Engine::g_galaxyScanCountdown <= 0) {
                    if (Engine::g_pendingGalaxyScan.exchange(false, std::memory_order_acq_rel)) {
                        // Gate 2 (dispatch): map still open and not loading.
                        if (!Engine::ShouldQueueOrbitalFromScanLevelChanged())
                        {
                            spdlog::info("Poller: dropped pending Orbital complete planetFormId=0x{:08X} (GalaxyStarMapMenu closed or LoadingMenu open — land/load)",
                                         Engine::g_galaxyScanPlanetFormId.load(std::memory_order_acquire));
                        }
                        else
                        {
                            DispatchPapyrusStatic("_GalaxyMapScanComplete");
                            spdlog::info("Poller: dispatched _GalaxyMapScanComplete (planetFormId=0x{:08X})",
                                         Engine::g_galaxyScanPlanetFormId.load(std::memory_order_acquire));
                        }
                    }
                }
            }
            else {
                Engine::g_galaxyScanCountdown = 0;
            }

            // === Pending StarMap panel repaint ===
            // _GalaxyMapScanComplete sets this (via QueueStarMapRefresh) once it has completed a
            // galaxy-map-scanned planet. We do the ID_93988 repaint HERE — on the main thread, where
            // UI calls are safe — so the open info panel jumps to 100% without a manual reselect. The
            // captured menu is validated against the live menuArray first (never derefs a closed menu).
            if (Engine::g_pendingStarMapRefresh.exchange(false, std::memory_order_acq_rel)) {
                if (Engine::RefreshStarMapPanelIfOpen())
                    spdlog::info("Poller: repainted StarMap panel after galaxy-map completion");
            }
        });
        spdlog::info("InstallScanSweepPoller: per-frame poller registered");
    }

    // Re-bind the Papyrus natives whenever a new game SESSION becomes active.
    //
    // Why this is needed: our scripts (CompletePlanetSurveyQuest /
    // CompletePlanetSurveyNative) are FORMLESS — nothing in the ESM attaches them
    // to a quest, so the VM never PINS their script types. When the player quits to
    // the Main Menu the VM tears the session down and unloads any unpinned script
    // type (VirtualMachine::typesToUnload / DropAllRunningData). Our C++ native
    // bindings live inside the dropped CompletePlanetSurveyNative ObjectTypeInfo, so
    // they die with it. We register in kPostDataLoad, which fires ONLY ONCE per
    // process and never again, and this SFSE build exposes no PapyrusInterface for
    // per-VM re-registration. Result: after a main-menu -> load cycle the console
    // commands call into unbound natives and the "script is no longer recognised".
    //
    // Fix: watch the session boundary (Main Menu opening = a session ended) and
    // re-run Papyrus::Register() once the player is back in gameplay. BindNativeMethod
    // is idempotent — it overwrites the type's function-table entry — so a redundant
    // re-bind (e.g. the first load after boot) is harmless. We do NOT re-run
    // Hook::Install here: that is a code-memory trampoline patch that persists for the
    // whole process; re-applying it would double-patch the call site.
    //
    // We POLL from a permanent task rather than sink MenuOpenCloseEvent because the
    // event-sink path crashes DLL init on 1.16.236–244 here (see InstallScanSweepPoller).
    // If the menu-name strings ever drift, IsMenuOpen simply returns false and this
    // no-ops (no crash) — the mod degrades to the old once-only behaviour.
    void InstallSessionReRegisterPoller()
    {
        auto* task = SFSE::GetTaskInterface();
        if (!task) {
            spdlog::error("InstallSessionReRegisterPoller: no task interface");
            return;
        }
        constexpr int kSessionSettleFrames = 60;  // ~1s after the loading screen closes

        task->AddPermanentTask([]() {
            auto* ui = RE::UI::GetSingleton();
            if (!ui)
                return;

            static const RE::BSFixedString kMainMenu {"MainMenu"};
            static const RE::BSFixedString kLoadingMenu {"LoadingMenu"};
            static const RE::BSFixedString kPauseMenu {"PauseMenu"};
            static const RE::BSFixedString kSettingsMenu {"SettingsMenu"};

            // Main-thread task, so plain statics are fine (no cross-thread access).
            static bool s_prevMainMenuOpen = false;
            static bool s_armed            = true;  // arm on first boot too (one redundant, harmless re-bind)
            static int  s_settle           = 0;

            // Instant Scan toggle sync: Settings are changed from the Pause (or Main) menu, so re-read
            // the toggle whenever those menus close during gameplay (falling edge; s_armed == false means
            // this session's natives are bound). The Main-Menu path is covered by the post-load sync
            // below. If a menu name ever drifts, IsMenuOpen returns false and only the load-time sync
            // remains (a changed toggle then applies on the next load).
            static bool s_prevSettingsUiOpen = false;
            const bool  settingsUiOpen       = ui->IsMenuOpen(kPauseMenu) || ui->IsMenuOpen(kSettingsMenu);
            if (s_prevSettingsUiOpen && !settingsUiOpen)
                Engine::g_handToggleOffUntilMs.store(0, std::memory_order_release);  // toggles may have changed
            if (s_prevSettingsUiOpen && !settingsUiOpen && !s_armed)
            {
                spdlog::info("Toggle sync: Pause/Settings menu closed -> re-reading Instant Scan");
                DispatchPapyrusStatic("_SyncInstantScan");
            }
            s_prevSettingsUiOpen = settingsUiOpen;

            // A loading screen closing can mean a DIFFERENT save is now loaded (quickload, or Load from
            // the Pause menu — neither passes through the Main Menu), so re-read the toggles then too
            // (review L2). Only while this session's natives are bound (s_armed == false); the
            // Main-Menu load path syncs after its re-bind below.
            static bool s_prevLoadingOpen = false;
            const bool  loadingOpen       = ui->IsMenuOpen(kLoadingMenu);
            if (s_prevLoadingOpen && !loadingOpen)
            {
                Engine::g_handToggleOffUntilMs.store(0, std::memory_order_release);
                if (!s_armed)
                {
                    spdlog::info("Toggle sync: loading screen closed -> re-reading Instant Scan");
                    DispatchPapyrusStatic("_SyncInstantScan");
                }
            }
            s_prevLoadingOpen = loadingOpen;

            const bool mainMenuOpen = ui->IsMenuOpen(kMainMenu);

            // Rising edge: the Main Menu just opened => the previous game session
            // ended (its formless script types, and our natives, were unloaded).
            // Arm a re-bind for the next time we reach gameplay, and drop any queued
            // scan/refresh so it can't fire a completion into the NEXT game session.
            if (mainMenuOpen && !s_prevMainMenuOpen)
            {
                s_armed = true;
                Engine::ResetPendingCompletionState();
                spdlog::info("Session boundary (Main Menu): cleared pending completion/refresh state");
            }
            s_prevMainMenuOpen = mainMenuOpen;

            if (!s_armed)
                return;

            // Only re-bind once we're truly back in gameplay: Main Menu closed AND
            // the loading screen gone, then settle a beat so VM re-init has finished.
            if (mainMenuOpen || loadingOpen) {
                s_settle = 0;
                return;
            }
            if (++s_settle < kSessionSettleFrames)
                return;

            Papyrus::Register();  // re-attach ALL the natives onto the fresh session's VM (one shared bind path)
            s_armed  = false;
            s_settle = 0;
            spdlog::info("Re-bound Papyrus natives for new game session (formless-script relink)");
            DispatchPapyrusStatic("_SyncInstantScan");  // apply / restore Instant Scan for this save's toggle
        });
        spdlog::info("InstallSessionReRegisterPoller: per-frame session-relink poller registered");
    }
}  // namespace Hook

namespace
{
    // Hand the ESM reader the ENGINE's own load order: every compiled plugin's path, master type
    // (full/medium/small) and runtime compile index, sequenced by the data handler's file list so
    // later files override earlier ones exactly like they do in-game. This is what lets DLC /
    // Creations planets (ShatteredSpace.esm, SFBGS00D.esm, SFBGS050.esm, …) resolve to their real
    // runtime FormIDs. Crash-safe: null-checked and bounded throughout; on ANY failure we simply
    // don't configure sources and the reader falls back to Starfield.esm alone (v1.4.0 behaviour).
    void ConfigureEsmSources() noexcept
    {
        try
        {
            auto* dh = RE::TESDataHandler::GetSingleton();
            if (!dh)
            {
                spdlog::warn("EsmSources: TESDataHandler unavailable; reader falls back to Starfield.esm");
                return;
            }

            wchar_t buf[MAX_PATH] {};
            const auto n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
            if (n == 0 || n >= MAX_PATH)
                return;
            const auto dataDir = std::filesystem::path {buf}.parent_path() / L"Data";

            // The compiled arrays give (type, runtime index) per file; array position IS the
            // compile index within that type's FormID space.
            struct Entry
            {
                const RE::TESFile* file;
                Esm::SourceFile    source;
                bool               consumed {false};
            };
            std::vector<Entry> entries;
            auto collect = [&](const RE::BSTArray<RE::TESFile*>& arr, Esm::MasterType type) {
                const auto count = std::min<std::uint32_t>(arr.size(), 0x1000);  // bounded (paranoia)
                for (std::uint32_t i = 0; i < count; ++i)
                {
                    const auto* file = arr[i];
                    if (!file)
                        continue;
                    const std::string name(file->fileName, strnlen(file->fileName, sizeof file->fileName));
                    if (name.empty())
                        continue;
                    entries.push_back({file, {dataDir / name, type, static_cast<std::uint16_t>(i)}});
                }
            };
            const auto& cc = dh->compiledFileCollection;
            collect(cc.files, Esm::MasterType::kFull);
            collect(cc.mediumFiles, Esm::MasterType::kMedium);
            collect(cc.smallFiles, Esm::MasterType::kSmall);
            if (entries.empty())
            {
                spdlog::warn("EsmSources: compiled file collection empty; reader falls back to Starfield.esm");
                return;
            }

            // Sequence by the data handler's master file list (true load order). Files the list
            // doesn't surface are appended afterwards in array order (full, medium, small) — the
            // per-type indices stay correct either way; only cross-type override order could vary.
            std::vector<Esm::SourceFile> sources;
            sources.reserve(entries.size());
            std::size_t guard = 0;
            for (auto* file : dh->files)
            {
                if (++guard > 0x2000)  // bounded walk of an engine-owned linked list
                    break;
                if (!file)
                    continue;
                for (auto& e : entries)
                {
                    if (!e.consumed && e.file == file)
                    {
                        e.consumed = true;
                        sources.push_back(e.source);
                        break;
                    }
                }
            }
            std::size_t appended = 0;
            for (auto& e : entries)
            {
                if (!e.consumed)
                {
                    sources.push_back(e.source);
                    ++appended;
                }
            }

            spdlog::info("EsmSources: configured {} plugins from the engine load order ({} full, {} medium, "
                         "{} small; {} not in the file list, appended)",
                         sources.size(), cc.files.size(), cc.mediumFiles.size(), cc.smallFiles.size(),
                         appended);
            for (const auto& s : sources)
                spdlog::debug("EsmSources:   [{}:{}] {}", static_cast<int>(s.type), s.runtimeIndex,
                              s.path.filename().string());
            Esm::SetSources(std::move(sources));
        }
        catch (const std::exception& e)
        {
            spdlog::error("EsmSources: failed ({}); reader falls back to Starfield.esm", e.what());
        }
        catch (...)
        {
            spdlog::error("EsmSources: failed (unknown); reader falls back to Starfield.esm");
        }
    }

    // Read the plugin files' galaxy data (the one-shot Esm parse) on a background thread as soon as
    // the load order is known. Pure file I/O + our own tables — no engine access — so it is safe off
    // the game's threads, and it does not hold up the game's load. Reason: the old-save repair
    // (TopUpInstantScannedSpecies) runs from the toggle sync right after a save load, on a game
    // thread, BEFORE any console command has had a chance to trigger the parse. Anything that asks for
    // the data while this is still running simply waits for it (std::call_once), as before.
    void WarmUpEsmData()
    {
        try
        {
            std::thread([] {
                try
                {
                    const auto t0     = std::chrono::steady_clock::now();
                    const auto health = Esm::GetParseHealth();
                    const auto ms     = std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - t0).count();
                    spdlog::info("EsmWarmup: plugin galaxy data read in the background in {} ms ({} life planets, "
                                 "{}/{} files, usable={})",
                                 ms, health.planets, health.sourcesParsed, health.sourcesTotal, health.Usable());
                }
                catch (...)
                {
                    spdlog::warn("EsmWarmup: background read faulted; the data is read on first use instead");
                }
            }).detach();
        }
        catch (const std::exception& e)
        {
            spdlog::warn("EsmWarmup: could not start the background read ({}); the data is read on first use", e.what());
        }
    }

    void MessageCallback(SFSE::MessagingInterface::Message* a_msg) noexcept
    {
        if (a_msg->type == SFSE::MessagingInterface::kPostDataLoad)
        {
            // Load-time offset self-check FIRST. If the address library has no offsets for this
            // runtime (the routine post-patch "SFSE ships before versionlib" case), degrade gracefully
            // instead of letting the first address-library resolution route through REX::FAIL and
            // hard-kill the game.
            //
            // When disabled we must do NOTHING that touches the engine — including binding the
            // natives: Papyrus::Register needs VirtualMachine::GetSingleton, and the re-bind poller's
            // task calls RE::UI::GetSingleton, BOTH of which CommonLibSF resolves internally via
            // REL::ID (e.g. RE::ID::GameVM::Singleton = 937585) → IDDB → REX::FAIL on the very
            // versionlib that just failed the probe. So the disabled path binds no natives (console
            // commands will report the script as unrecognised — unavoidable without the VM), installs
            // no hooks/pollers, loads no ESM, writes no GMSTs. CheckOffsets() already logged the one
            // ERROR line naming the cause and showed the player a non-blocking notice.
            if (!Engine::CheckOffsets())
            {
                spdlog::info("CompletePlanetSurvey initialized DISABLED: no natives bound, no hooks installed; "
                             "the game runs normally and console commands are unavailable until an updated "
                             "address library is installed");
                return;
            }

            Engine::ResolveOffsets();  // direct RVA binding from the probe's parse — no IDDB, no REX::FAIL
            Engine::g_offsetsValid.store(true, std::memory_order_release);

            ConfigureEsmSources();  // must precede any Esm:: query (the parse is one-shot)
            Papyrus::Register();
            Hook::Install();
            Hook::InstallInstantScanHook();     // ID_52157 → ID_52158: one scan counts as the full requirement
            Hook::InstallStarMapScanHook();     // ScanLevelChanged → Orbital queue (v1.4 path)
            Hook::InstallStarMapRefreshHook();  // capture focused planet + panel controller
            Hook::InstallScanSweepPoller();
            Hook::InstallSessionReRegisterPoller();  // re-bind natives after main-menu -> load (formless scripts)
            Engine::CaptureVanillaScanCounts();  // read-only: the full count one Instant Scan must add
            WarmUpEsmData();                     // background: the old-save repair needs the species lists
            spdlog::info("CompletePlanetSurvey initialized");
        }
    }
}  // namespace

SFSE_PLUGIN_LOAD(const SFSE::LoadInterface* a_sfse)
{
    // SFSE::Init → API.cpp: log, messaging/task/trampoline interfaces, trampoline pool.
    // hook=false: we use REL::GetTrampoline().write_call, not FHookStore.
    // trampolineSize: 4× write_call<5> (Hand + Instant Scan + Orbital + panel capture) ~14 bytes each.
    // logLevel defaults (InitInfo): Info under NDEBUG, Debug otherwise — matches our intent.
    SFSE::Init(a_sfse, {
        .log         = true,
        .logPattern  = "[%Y-%m-%d %H:%M:%S.%e] [%t] [%L] %v",
        .trampoline  = true,
        .trampolineSize = 128,
        .hook        = false,
    });
    // Flush every line: Starfield kills the process on exit without clean spdlog shutdown.
    spdlog::flush_on(spdlog::get_level());
    spdlog::info("{} v{} loading", SFSE::GetPluginName(), SFSE::GetPluginVersion().string());

    const auto* messaging = SFSE::GetMessagingInterface();
    if (!messaging || !messaging->RegisterListener(MessageCallback))
    {
        spdlog::critical("Failed to register messaging listener");
        return false;
    }
    return true;
}
