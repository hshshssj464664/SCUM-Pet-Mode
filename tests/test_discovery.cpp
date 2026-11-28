// Unit test for the UE4 discovery pipeline.
//
// The mod cannot be validated without a running SCUM server, but its single
// riskiest piece of logic can be: FName pool layout, handle math, and the
// structural validator. This test builds a synthetic FNamePool inside this
// executable's own .data section, laid out exactly the way UE4's
// FNameEntryAllocator lays names out, and then asks the real discovery code to
// find it with no hints at all.
//
// A passing run proves:
//   * the FNameEntry header encoding (bIsWide in the low bit, length in the
//     high 15 bits) is decoded correctly,
//   * FNameEntryHandle -> address math is correct, including the fact that an
//     index is a byte offset in stride units, not an ordinal,
//   * the "None"/"ByteProperty"/... fingerprint discriminates real pools from
//     coincidental matches,
//   * the writable-section scanner reaches a real global in .data.
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "core/state_store.h"
#include "game/item_rules.h"
#include "game/melee_play_rate.h"
#include "game/melee_template.h"
#include "game/target_rules.h"
#include "ue4/discovery.h"
#include "ue4/fname_pool.h"
#include "ue4/offsets.h"
#include "ue4/reflection.h"

namespace {

constexpr int32_t kStride = 2;          // Layout::nameEntryStride default
constexpr int32_t kBlockBytes = 65536;  // FNameBlockSize
constexpr int32_t kBlockOffsetBits = 16;

alignas(16) uint8_t g_block0[kBlockBytes];
alignas(16) uint8_t g_block1[kBlockBytes];

// Mirrors FNameEntryAllocator: LOCK, CurrentBlock, CurrentByteCursor, Blocks[].
struct FakeNamePool {
    uint8_t padding[8];
    int32_t currentBlock;
    int32_t currentCursor;
    void*   blocks[8];
};

// Deliberately a plain global so it lands in .data where the scanner looks.
FakeNamePool g_pool;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    std::printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) ++g_failures;
}

// Writes one name into `block` starting at byte offset `cursor` and returns the
// FNameEntryHandle the allocator would assign (offset in stride units).
uint32_t WriteName(uint8_t* block, int32_t& cursor, const std::string& text) {
    const uint32_t handle = static_cast<uint32_t>(cursor / kStride);
    const uint16_t header = static_cast<uint16_t>(text.size() << 1);  // bIsWide = 0
    std::memcpy(block + cursor, &header, sizeof(header));
    std::memcpy(block + cursor + sizeof(header), text.data(), text.size());

    size_t used = sizeof(header) + text.size();
    used = ((used + kStride - 1) / kStride) * kStride;  // align up to Stride
    cursor += static_cast<int32_t>(used);
    return handle;
}

}  // namespace

int main() {
    // Unbuffered so a crash still shows how far the test got.
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    pet::log::Init(L"PetModTestLogs");
    std::printf("=== ScumPetMod discovery test ===\n");

    // --- build a synthetic name pool ---------------------------------------
    std::memset(g_block0, 0, sizeof(g_block0));
    std::memset(g_block1, 0, sizeof(g_block1));

    // The real UE4 built-in name order, so the fingerprint has a full table to
    // match against.
    static const char* const kHead[] = {"None",         "ByteProperty", "IntProperty",  "BoolProperty",
                                        "FloatProperty", "ObjectProperty", "NameProperty", "DelegateProperty"};

    int32_t cursor0 = 0;
    std::vector<uint32_t> headHandles;
    for (const char* name : kHead) headHandles.push_back(WriteName(g_block0, cursor0, name));

    const uint32_t actorHandle = WriteName(g_block0, cursor0, "BP_Guard_Lvl_5_Radiation_C");
    const uint32_t worldHandle = WriteName(g_block0, cursor0, "World");

    std::printf("\n[setup] head handles:");
    for (size_t i = 0; i < headHandles.size(); ++i) std::printf(" %s=%u", kHead[i], headHandles[i]);
    std::printf("\n[setup] actorHandle=%u worldHandle=%u, block0 consumed %d/%d bytes\n", actorHandle, worldHandle,
                cursor0, kBlockBytes);

    Check(headHandles[0] == 0, "'None' is at handle 0");
    Check(headHandles[1] == 3, "'ByteProperty' is at handle 3 -- an index is a byte offset, not an ordinal");

    // A second block, to prove the block/offset split is not just identity.
    constexpr uint32_t kSecondBlockOffset = 5;
    int32_t cursor1 = static_cast<int32_t>(kSecondBlockOffset) * kStride;
    const uint32_t zombieLocalHandle = WriteName(g_block1, cursor1, "Zombie");
    const uint32_t zombieHandle = (1u << kBlockOffsetBits) | zombieLocalHandle;

    std::memset(&g_pool, 0, sizeof(g_pool));
    g_pool.currentBlock = 1;
    g_pool.currentCursor = cursor0;
    g_pool.blocks[0] = g_block0;
    g_pool.blocks[1] = g_block1;

    std::printf("[setup] synthetic pool at %p (blocks[0]=%p blocks[1]=%p) zombieHandle=0x%X\n",
                static_cast<void*>(&g_pool), static_cast<void*>(g_block0), static_cast<void*>(g_block1),
                zombieHandle);

    pet::ue4::Layout layout;  // defaults: stride 2, wideBitIsLow true, blocks at +0x10

    // --- 1. handle math ----------------------------------------------------
    std::printf("\n[1] ResolveNameEntry handle math\n");
    {
        const auto pool = reinterpret_cast<uintptr_t>(&g_pool);

        Check(pet::ue4::ResolveNameEntry(pool, 0, layout) == reinterpret_cast<uintptr_t>(g_block0),
              "handle 0 resolves to block0 + 0");

        const uintptr_t expected = reinterpret_cast<uintptr_t>(g_block0) +
                                   static_cast<uintptr_t>(actorHandle) * kStride;
        Check(pet::ue4::ResolveNameEntry(pool, static_cast<int32_t>(actorHandle), layout) == expected,
              "handle 17 resolves to block0 + 17 * stride");

        const uintptr_t secondExpected = reinterpret_cast<uintptr_t>(g_block1) +
                                         static_cast<uintptr_t>(kSecondBlockOffset) * kStride;
        Check(pet::ue4::ResolveNameEntry(pool, static_cast<int32_t>(zombieHandle), layout) == secondExpected,
              "handle 0x10005 resolves through blocks[1] to +5 * stride");

        Check(pet::ue4::ResolveNameEntry(pool, 0x7FFF0000, layout) == 0, "absurd block index is rejected");
        Check(pet::ue4::ResolveNameEntry(pool, -1, layout) == 0, "negative index is rejected");
    }

    // --- 2. entry decoding -------------------------------------------------
    std::printf("\n[2] FNameEntry decoding\n");
    {
        const auto pool = reinterpret_cast<uintptr_t>(&g_pool);

        const auto decoded = pet::ue4::DecodeName(pool, static_cast<int32_t>(actorHandle), layout);
        Check(decoded.ok, "entry decodes ok");
        Check(decoded.text == "BP_Guard_Lvl_5_Radiation_C",
              "entry text is correct (got '" + decoded.text + "')");
        Check(!decoded.wide, "entry flagged narrow");

        const auto none = pet::ue4::DecodeName(pool, 0, layout);
        Check(none.ok && none.text == "None", "handle 0 decodes to 'None'");

        const auto zombie = pet::ue4::DecodeName(pool, static_cast<int32_t>(zombieHandle), layout);
        Check(zombie.ok && zombie.text == "Zombie", "cross-block entry decodes to 'Zombie'");

        // Decoding a mid-name offset must not produce a plausible name.
        const auto midName = pet::ue4::DecodeName(pool, 1, layout);
        Check(!midName.ok || midName.text != "None", "handle 1 (mid-'None') does not decode to a valid name");
    }

    // --- 3. the validator accepts the real pool ----------------------------
    std::printf("\n[3] ValidateNamePool on the synthetic pool\n");
    {
        std::string sample;
        const bool ok = pet::ue4::discovery::ValidateNamePool(reinterpret_cast<uintptr_t>(&g_pool), layout, &sample);
        Check(ok, "structural validator accepts the pool (entry0='" + sample + "')");
    }

    // --- 4. the validator rejects near-miss pools --------------------------
    std::printf("\n[4] ValidateNamePool rejects near misses\n");
    {
        FakeNamePool wrongBlock{};
        wrongBlock.currentBlock = 1;
        wrongBlock.currentCursor = cursor0;
        wrongBlock.blocks[0] = g_block1;  // valid memory, wrong contents
        Check(!pet::ue4::discovery::ValidateNamePool(reinterpret_cast<uintptr_t>(&wrongBlock), layout, nullptr),
              "pool whose block0 is not a name table is rejected");

        FakeNamePool noBlocks{};
        Check(!pet::ue4::discovery::ValidateNamePool(reinterpret_cast<uintptr_t>(&noBlocks), layout, nullptr),
              "zeroed pool (no blocks) is rejected");

        Check(!pet::ue4::discovery::ValidateNamePool(0, layout, nullptr), "null pool is rejected");

        // The validator now requires a run of consecutive plausible names rather
        // than two fixed ones, so corrupting an entry inside that window must be
        // rejected. (This replaced a two-point fingerprint that passed a real
        // pool only by accident.)
        // headHandles[2] is "IntProperty"; its text starts one header further in.
        uint8_t* const victim = g_block0 + static_cast<size_t>(headHandles[2]) * kStride + sizeof(uint16_t);
        const uint8_t original = *victim;
        *victim = 0x01;  // control character -> decode rejected
        const bool stillValid =
            pet::ue4::discovery::ValidateNamePool(reinterpret_cast<uintptr_t>(&g_pool), layout, nullptr);
        *victim = original;
        Check(!stillValid, "damaging an entry inside the validated window is rejected (stricter contract)");
        Check(victim[0] == 'I', "sanity: the byte just corrupted was the start of 'IntProperty'");
        Check(pet::ue4::discovery::ValidateNamePool(reinterpret_cast<uintptr_t>(&g_pool), layout, nullptr),
              "pool validates again once the byte is restored");
    }

    // --- 5. step-by-step, then end-to-end ----------------------------------
    std::printf("\n[5] Discovery pipeline, step by step\n");
    {
        const auto module = pet::mem::GetMainModule();
        Check(module.has_value(), "host module resolved");
        if (!module.has_value()) {
            std::printf("\n=== TESTS FAILED ===\n");
            return 1;
        }
        std::printf("  module '%s' base=%s size=0x%zX\n", module->name.c_str(),
                    pet::mem::Hex(module->base).c_str(), module->size);

        pet::ue4::Layout scanLayout;
        const pet::ue4::discovery::NamePoolResult found =
            pet::ue4::discovery::FindNamePool(*module, scanLayout);
        std::printf("  FindNamePool -> global=%s pool=%s isPointer=%d stride=%d wideBitLow=%d head={%s,%s} matched=%d\n",
                    pet::mem::Hex(found.pool).c_str(), pet::mem::Hex(found.pool).c_str(), found.poolIsPointer,
                    found.entryStride, found.wideBitIsLow, found.sample0.c_str(), found.sample1.c_str(),
                    found.validatedEntries);

        Check(found.pool == reinterpret_cast<uintptr_t>(&g_pool),
              "scanner located the synthetic pool in .data with no hints");
        Check(found.validatedEntries >= 8, "the full built-in name head matched (got " +
                                               std::to_string(found.validatedEntries) + "/8)");

        const pet::ue4::discovery::ObjectArrayResult arr =
            pet::ue4::discovery::FindObjectArray(*module, scanLayout);
        Check(arr.array == 0, "object-array discovery correctly finds nothing in a non-game process");
    }

    std::printf("\n[6] End-to-end: ue4::Initialize()\n");
    {
        const bool resolved = pet::ue4::Initialize();
        std::printf("  ue4::Initialize() returned %s (false is expected: no object array here)\n",
                    resolved ? "true" : "false");

        const pet::ue4::Resolved& r = pet::ue4::Get();
        Check(r.namesReady, "name pool resolved");
        Check(r.gNames == reinterpret_cast<uintptr_t>(&g_pool),
              "resolved pool is the synthetic one (expected " +
                  pet::mem::Hex(reinterpret_cast<uintptr_t>(&g_pool)) + ", got " + pet::mem::Hex(r.gNames) + ")");
        Check(!r.objectsReady, "object array correctly not found");
        Check(!r.ready, "UE4 layer reports not-ready, so the mod would stay dormant instead of crashing the server");
    }

    // --- 7. NameToString through the resolved global -----------------------
    std::printf("\n[7] NameToString via the resolved global\n");
    {
        pet::ue4::FName name;
        name.comparisonIndex = static_cast<int32_t>(actorHandle);
        name.number = 0;
        Check(pet::ue4::NameToString(name) == "BP_Guard_Lvl_5_Radiation_C", "NameToString resolves the actor name");

        name.number = 12;
        Check(pet::ue4::NameToString(name) == "BP_Guard_Lvl_5_Radiation_C_12",
              "NameToString appends the instance number");

        pet::ue4::FName bad;
        bad.comparisonIndex = 0x7FFF0000;
        Check(pet::ue4::NameToString(bad).empty(), "out-of-range FName yields an empty string, not a crash");
    }

    // --- 8. name normalisation ---------------------------------------------
    std::printf("\n[8] Name normalisation\n");
    {
        Check(pet::ue4::NormalizeObjectName("BP_Guard_C") == "BP_Guard", "_C suffix is stripped");
        Check(pet::ue4::NormalizeObjectName("Default__BP_Guard_C") == "BP_Guard",
              "Default__ prefix and _C suffix are stripped");
        Check(pet::ue4::NormalizeObjectName("ConZCharacter") == "ConZCharacter", "plain names are untouched");
    }

    // --- 9. the exact first-deployment crash --------------------------------
    // Live run #1 faulted inside DecodeNameEntry reading 0x10000000000000000:
    // a garbage pointer out of the game's .data reached ReadAt, and IsReadable's
    // bounds check wrapped (address + length == 4), so it reported the address as
    // readable. These cases pin that behaviour down for good.
    std::printf("\n[9] pointer-arithmetic overflow guards (regression)\n");
    {
        constexpr uintptr_t kGarbage = 0xFFFFFFFFFFFFFFFFULL;  // all-ones, straight from the crash dump

        Check(!pet::mem::IsReadable(kGarbage, 2), "IsReadable rejects the all-ones pointer (previously wrapped to 1 and said yes)");
        Check(!pet::mem::IsReadable(kGarbage, 0x100), "IsReadable rejects the all-ones pointer with a larger length");
        Check(!pet::mem::IsReadable(0xFFFFFFFFFFFFFFFEULL, 4), "IsReadable rejects a pointer whose range wraps");
        Check(!pet::mem::IsReadable(0x0000FFFFFFFFFFFFULL, 4), "IsReadable rejects a range that wraps the user limit");
        Check(!pet::mem::IsReadable(kGarbage, 0), "IsReadable rejects a zero length");
        Check(pet::ue4::ReadAt<uint16_t>(kGarbage, 0xABCD) == 0xABCD, "ReadAt returns the fallback instead of faulting");

        FakeNamePool poisoned{};
        poisoned.currentBlock = 1;
        poisoned.currentCursor = 64;
        poisoned.blocks[0] = reinterpret_cast<void*>(kGarbage);
        poisoned.blocks[1] = reinterpret_cast<void*>(kGarbage);

        const auto decoded = pet::ue4::DecodeName(reinterpret_cast<uintptr_t>(&poisoned), 0, layout);
        Check(!decoded.ok, "DecodeName on a pool poisoned with 0xFFFF... returns not-ok (this was the live crash)");

        Check(!pet::ue4::discovery::ValidateNamePool(reinterpret_cast<uintptr_t>(&poisoned), layout, nullptr),
              "ValidateNamePool rejects the poisoned pool");

        const uintptr_t resolved = pet::ue4::ResolveNameEntry(reinterpret_cast<uintptr_t>(&poisoned), 0, layout);
        std::printf("  (ResolveNameEntry returned %s without faulting)\n", pet::mem::Hex(resolved).c_str());
        Check(true, "ResolveNameEntry on a poisoned pool did not fault");
    }

    // --- 10. attack speed: the rule that decides what a PlayRate is ----------
    // The pet's attack speed is one multiply on the PlayRate inside the melee action it swings,
    // and for 13.7 live hours that multiply was never applied (the log line reporting it never
    // appeared). The gate that caused that lives in the ProcessEvent watcher and cannot be tested
    // off-server, but the arithmetic and its guard can be -- and they decide whether a swing goes
    // out scaled, unscaled, or carrying a value the engine cannot use.
    std::printf("\n[10] melee PlayRate scaling (attack speed)\n");
    {
        using pet::game::hooks::ScaleMeleePlayRate;

        // The default, with no config file loaded: the key does not exist yet, so the built-in
        // constant answers and the pet is multiplied by 1.6 out of the box. This is the behaviour
        // the live server had, now stated as a test instead of living in one line of a .cpp.
        Check(pet::game::hooks::PetMeleePlayRateMultiplier() == 1.6f,
              "with no config loaded the built-in multiplier is 1.6 (x1.6 for every level)");

        // The live numbers this was built from: the prisoner boxing template the pet borrows
        // before anything bladed has swung (0.810406, measured 09-20 10:53 -- the value the ask
        // quotes as x1.6 -> 1.2966), and the 1.0 the pet's OWN swing carried in the session where
        // the boost did land (09-19 23:16, logged "1.000 -> 1.600").
        const float fromTemplate = ScaleMeleePlayRate(0.810406f, 1.6f);
        Check(fromTemplate > 1.296f && fromTemplate < 1.297f,
              "0.810406 x 1.6 = 1.2966 -- the value the mod intends to send");
        Check(ScaleMeleePlayRate(1.0f, 1.6f) == 1.6f,
              "1.0 x 1.6 = 1.6 -- the live session that did work");

        // A multiplier of 1 is legal and means "leave the animation alone". A key that is present
        // but neutral must not be treated as a mistake, and a value below 1 is a slow-down.
        Check(ScaleMeleePlayRate(0.810406f, 1.0f) == 0.810406f, "multiplier 1.0 leaves the rate untouched");
        Check(ScaleMeleePlayRate(1.0f, 0.5f) == 0.5f, "a multiplier below 1 slows the swing down");

        // What is NOT a PlayRate. The zeroed argument block of the mod's first probe carries 0.0 at
        // +16, and a "scaled" 0 written back would be a no-op that still reported success; a
        // garbage word must never be multiplied by 1.6 and handed to the engine.
        Check(ScaleMeleePlayRate(0.0f, 1.6f) == 0.0f, "a zeroed block is left alone");
        Check(ScaleMeleePlayRate(1234.5f, 1.6f) == 1234.5f, "an implausible rate is left alone");
        Check(ScaleMeleePlayRate(-1.0f, 1.6f) == -1.0f, "a negative rate is left alone");
        Check(ScaleMeleePlayRate(10.0f, 1.6f) == 10.0f, "the upper bound stays exclusive, as the live code had it");

        // Multipliers the config could hold. 0 means "use the mod's built-in constant" and is
        // resolved by the caller BEFORE this runs, so a 0 arriving here must not blank the
        // pet's animation by multiplying it by zero.
        Check(ScaleMeleePlayRate(0.810406f, 0.0f) == 0.810406f, "multiplier 0 leaves the rate untouched");
        Check(ScaleMeleePlayRate(0.810406f, -2.0f) == 0.810406f, "a negative multiplier leaves the rate untouched");

        // NaN is what an uninitialised float looks like. NaN fails every comparison, so the guard
        // rejects it instead of propagating it into the engine's animation. It is asserted with
        // isnan rather than ==, because NaN != NaN by definition -- and that is the very property
        // the guard relies on, so writing the test the other way would have tested nothing.
        const float nan = std::nanf("");
        Check(std::isnan(ScaleMeleePlayRate(nan, 1.6f)),
              "a NaN rate is left alone (1.6 x NaN would be a NaN animation rate)");
        Check(ScaleMeleePlayRate(0.810406f, nan) == 0.810406f, "a NaN multiplier leaves the rate untouched");
    }

    // --- 11. 从主人手里拿走一件：判据真值表 + 状态落盘的形状 -------------------
    //
    // 2026-09-22 回滚把"口袋/上交/取回/容器携带"和"亲密度/喂食"两整套删掉了，所以这一节
    // 里原来的口袋/档位/容器/归还那些断言都不存在了。**留下来的**是别的功能还在依赖、
    // 而且都曾经出过错的东西：
    //
    //   1. `HandIsEmptyAfterDrop` 的真值表 —— 复活取针那一步的判据（它现在在
    //      src/game/item_rules.cpp，随 bag.cpp 一起搬过去了）。这张表是拿线上日志换来的：
    //      UFunction 在东西刚被拿走时仍然报告"还拿着"，只有 `_itemInHands` 字段是权威；
    //   2. 状态文件"写 -> 重启 -> 回读"，以及那个 **NUL 结尾的脏 steamId** —— 线上文件里
    //      真实存在，不归一化就会把同一个玩家劈成两条记录。
    std::printf("\n[11] hand-item rules, state round trip, dirty key\n");
    {
        using namespace pet::game;
        namespace store = pet::store;

        Check(!HandIsEmptyAfterDrop(/*dropInvoked=*/false, /*ufnReportsItem=*/false,
                                    /*fieldReadable=*/true, /*fieldReportsItem=*/false),
              "nothing was invoked: the hand is never considered empty, even if both sources say so");
        Check(HandIsEmptyAfterDrop(true, true, true, false),
              "the field says the hand is empty: the lagging UFunction does not make this a failure");
        Check(HandIsEmptyAfterDrop(true, false, false, false),
              "the UFunction says the hand is empty and the field could not be read: still a success");
        Check(!HandIsEmptyAfterDrop(true, true, true, true),
              "both sources say the item is still held: a genuine failure");
        Check(!HandIsEmptyAfterDrop(true, true, false, false),
              "the field could not be read: 'unknown' must not be treated as 'empty'");
        Check(HandIsEmptyAfterDrop(true, false, true, true),
              "the UFunction is authoritative when it says the hand is empty");

        Check(LabelOfPath("/Game/ConZ_Files/Items/Phoenix_Tears.Phoenix_Tears_C") == "Phoenix_Tears_C",
              "the short name is what follows the last dot");
        Check(LabelOfPath("Phoenix_Tears_C") == "Phoenix_Tears_C",
              "a bare short name is returned as-is (early versions stored only that)");
        Check(LabelOfPath("") == "<空>", "an empty path says so instead of returning nothing");

        wchar_t tempRoot[MAX_PATH]{};
        ::GetTempPathW(MAX_PATH, tempRoot);
        const std::filesystem::path dir =
            std::filesystem::path(tempRoot) / (L"PetModStateTest_" + std::to_wstring(::GetCurrentProcessId()));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);

        const std::filesystem::path statePath = dir / "PetModState.json";
        const std::string cleanId = "76561198000000000";
        const std::string dirtyId = cleanId + std::string(1, '\0');  // 线上真实存在的那条脏 key

        {
            std::ofstream file(statePath, std::ios::binary);
            file << "{\n  \"Pets\": {\n"
                 << "    \"" << cleanId << "\": {\"Level\": 9, \"Name\": \"player\", \"Owned\": true},\n"
                 << "    \"" << cleanId << "\\u0000\": {\"Level\": 1, \"Name\": \"\", \"Owned\": false}\n"
                 << "  }\n}\n";
        }

        Check(store::NormalizeSteamId(dirtyId) == cleanId, "a NUL-terminated steamId normalises to the clean one");
        Check(store::NormalizeSteamId(" " + cleanId + "\r\n") == cleanId, "surrounding whitespace is trimmed");
        Check(store::NormalizeSteamId(cleanId) == cleanId, "normalisation is idempotent");
        Check(store::NormalizeSteamId("").empty(), "an empty id stays empty");

        store::StateStore fresh;
        Check(fresh.Load(statePath), "the hand-written state file loads");
        store::PetRecord record;
        Check(fresh.TryGet(cleanId, record) && record.level == 9,
              "the clean steamId resolves to the real record (level 9)");
        Check(fresh.TryGet(dirtyId, record) && record.level == 9,
              "the DIRTY steamId resolves to the SAME record, not to the empty NUL twin");
        Check(record.name == "player", "the dirty id does not read the empty record's blank name");

        Check(fresh.SetRescueUsedToday(dirtyId, 20260922, 3), "the rescue quota is written through the dirty id");
        Check(fresh.SetCombatMode(dirtyId, "guard") == "guard", "the combat mode is written");
        fresh.Save();

        store::StateStore reopened;
        Check(reopened.Load(statePath), "the rewritten file loads again (this is the restart)");
        Check(reopened.GetRescueUsedToday(cleanId, 20260922) == 3,
              "the rescue quota survives the restart under the CLEAN id (registered in both Load and Save)");
        Check(reopened.GetRescueUsedToday(cleanId, 20260923) == 0,
              "a different day reads as zero -- the quota cannot be refreshed by a day change");
        Check(reopened.GetCombatMode(cleanId) == "guard", "the combat mode survives the restart");

        {
            const std::filesystem::path legacyPath = dir / "LegacyBag.json";
            {
                std::ofstream file(legacyPath, std::ios::binary);
                file << "{\"Version\": 5, \"Pets\": {\"" << cleanId
                     << "\": {\"Level\": 7, \"Affection\": 500, \"AffectionToday\": 30,"
                        " \"AffectionDay\": 20260922,"
                        " \"BagItems\": [{\"Class\": \"/Game/X.BP_Needle.BP_Needle_C\","
                        " \"Label\": \"BP_Needle_C\", \"Count\": 2}],"
                        " \"BagState\": \"pending-take\", \"BagActorName\": \"BP_Loot_C_1\","
                        " \"BagActorState\": \"carried\", \"RescueUsedToday\": 1,"
                        " \"RescueDay\": 20260922}}}";
                // 必须显式关闭：下面立刻就要读这个文件，而析构要到作用域结束才发生
                // （缓冲区没落盘的话读到的是一份空文件 —— 这一条是实测踩出来的）。
            }
            store::StateStore legacy;
            Check(legacy.Load(legacyPath), "a pre-rollback file (with pocket/container/affection keys) still loads");
            store::PetRecord legacyRecord;
            Check(legacy.TryGet(cleanId, legacyRecord) && legacyRecord.level == 7,
                  "the fields that still exist are read normally");
            Check(legacy.GetRescueUsedToday(cleanId, 20260922) == 1,
                  "and the rescue quota from that old file is honoured");
        }

        std::filesystem::remove_all(dir, ec);
    }

    // --- 12. 配置：被回滚掉的两段不再写出，留下来的一切照旧 ---------------------
    // PetMod.json 每次启动都会被 Mod 重写（Load 的结尾是 Save()），所以"哪些段会被写回去"
    // 是能被证伪的：读一份**带老段**的配置，Save 一次，再看文件里还剩什么。
    std::printf("\n[12] config: the rolled-back sections are gone, the rest round-trips\n");
    {
        namespace config = pet::config;

        wchar_t tempRoot[MAX_PATH]{};
        ::GetTempPathW(MAX_PATH, tempRoot);
        const std::filesystem::path dir =
            std::filesystem::path(tempRoot) / (L"PetModConfigTest_" + std::to_wstring(::GetCurrentProcessId()));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
        const std::filesystem::path cfgPath = dir / "PetMod.json";

        {
            config::Config fresh;
            Check(fresh.Load(cfgPath), "a missing config is written with defaults and loads");
            Check(fresh.revive.enable, "Revive.Enabled defaults to true (the one feature kept)");
            Check(fresh.revive.itemClassHint == "Phoenix_Tears",
                  "the needle hint defaults to the name the game actually uses");
            Check(fresh.revive.itemCount == 1, "ItemCount is 1 -- a hand holds one item actor, not a counter");
            Check(fresh.battlePass.enable == false, "BattlePass still defaults to off (it changes nothing by default)");

            std::ifstream back(cfgPath);
            const std::string text((std::istreambuf_iterator<char>(back)), std::istreambuf_iterator<char>());
            Check(text.find("\"Revive\"") != std::string::npos, "the rewritten file carries the Revive section");
            Check(text.find("\"BattlePass\"") != std::string::npos, "the rewritten file carries BattlePass");
            Check(text.find("\"Levels\"") != std::string::npos, "the rewritten file carries the level table");
            Check(text.find("\"Bag\"") == std::string::npos,
                  "the rewritten file has NO Bag section -- the pocket/carry feature is gone");
            Check(text.find("\"Affection\"") == std::string::npos,
                  "the rewritten file has NO Affection section -- feeding is gone");
            Check(text.find("\"PetBag\"") == std::string::npos && text.find("\"PetAffection\"") == std::string::npos,
                  "and no command switches for the removed commands (a switch with no command is a fake knob)");
        }

        {
            std::ofstream file(cfgPath, std::ios::binary);
            file << R"({"Bag": {"Enabled": true, "MinLevel": 3, "MaxSlots": 1},
                       "Affection": {"Enabled": true, "Max": 1000, "PreferFoods": ["Chocolate"]},
                       "Revive": {"Enabled": true, "ItemClassHint": "Phoenix_Tears", "ItemCount": 3,
                                  "DelaySeconds": 7, "DailyLimit": 2, "RequirePetAlive": false},
                       "Levels": [{"Level": 1, "BagSlots": 4}, {"Level": 2}]})";
        }
        {
            config::Config loaded;
            Check(loaded.Load(cfgPath), "a config that still carries the rolled-back sections loads");
            Check(loaded.revive.delaySeconds == 7, "Revive.DelaySeconds is honoured");
            Check(loaded.revive.dailyLimit == 2, "Revive.DailyLimit is honoured");
            Check(loaded.revive.requirePetAlive == false, "Revive.RequirePetAlive is honoured");
            Check(loaded.revive.itemCount == 1,
                  "Revive.ItemCount=3 is clamped to 1 -- the needle leaves the hand as one whole item");
            Check(loaded.LevelFor(1).bagSlots == 4,
                  "Levels[].BagSlots is still read and written even though nothing uses it any more");

            Check(loaded.Save(), "the sanitised config saves");
            std::ifstream back(cfgPath);
            const std::string text((std::istreambuf_iterator<char>(back)), std::istreambuf_iterator<char>());
            Check(text.find("\"Bag\"") == std::string::npos,
                  "the operator's old Bag section is dropped on the next save (its feature no longer exists)");
            Check(text.find("\"Affection\"") == std::string::npos, "same for the old Affection section");
            Check(text.find("\"BagSlots\"") != std::string::npos,
                  "but the Levels column stays -- dropping it would rewrite the operator's level table");
            Check(text.find("\"Revive\"") != std::string::npos && text.find("\"Phoenix_Tears\"") != std::string::npos,
                  "and the Revive section keeps its values (otherwise the needle hint vanishes on restart)");
        }

        std::filesystem::remove_all(dir, ec);
    }


    // --- 14. 目标分类：宠物只打生物，绝不打玩家 ----------------------------------
    //
    // The operator's long-standing bug ("the pet attacks its owner and other players"). The
    // name-only half of the classifier is pure logic, so it is tested here with the class names
    // that this server's own log actually shows; the reflection half (asking a pawn for its
    // controller) needs a live game and is exercised on the server instead.
    std::printf("\n[14] target filter: player vs creature classification\n");
    {
        namespace rules = pet::game::rules;
        constexpr std::string_view kPetClass = "BP_Guard_Lvl_5_Radiation_C";

        // The names below are copied out of the live log, not invented:
        //   BP_Guard_Lvl_5_Radiation_C  -- the pet        (MELEE-WATCH 'template <- live execution')
        //   BP_Prisoner_C               -- a player's pawn (NEARBY, 304/79 cm from the pet)
        //   BP_PrisonerCorpse_C         -- a corpse       (APPEARANCE-LIVE survey)
        //   BP_Drifter_Lvl_1_C$         -- a wild NPC     (admin SpawnArmedNPC, cur.log 17:14:25)
        //   BP_Zombie_Hospital_Normal_C / BP_Boar_ / BP_Wolf_C -- prey (APPEARANCE-LIVE survey)
        const std::unordered_set<void*> none;
        auto classify = [&](void* pawn, std::string name, bool playerControlled, bool isOwner, bool isPet) {
            return rules::ClassifyFromEvidence(pawn, std::move(name), playerControlled, isOwner, isPet, none,
                                               kPetClass);
        };

        int dummy = 0;
        void* pawn = &dummy;

        // The owner, and any other player, whatever their class is called.
        Check(classify(pawn, "BP_Prisoner_C", true, false, false).kind == rules::PawnKind::Player,
              "a pawn driven by a player controller is a player");
        Check(classify(pawn, "BP_Prisoner_C", false, true, false).kind == rules::PawnKind::Player,
              "the owner is a player even when no controller can be read");
        // A wild NPC with no controller is NOT a player -- the mistake that would make the pet
        // refuse to fight half the map.
        Check(classify(pawn, "BP_Drifter_Lvl_1_C$", false, false, false).kind == rules::PawnKind::Creature,
              "a controller-less wild NPC ('BP_Drifter_Lvl_1_C$') is a creature, not a player");

        // The mod's own pawns: itself, and the loader zombie that carries the pet's class.
        Check(classify(pawn, "BP_Guard_Lvl_5_Radiation_C", false, false, true).kind == rules::PawnKind::Pet,
              "the pet itself is never a target");
        // Deliberately NOT "same class as the pet -> not a target": the pet's class is
        // BP_Guard_Lvl_5_Radiation_C, which the GAME also spawns in the radiation zone, so that
        // rule would stop the pet defending its owner from a real radiation guard. The mod's own
        // guards are excluded by POINTER instead (the set test below).
        Check(classify(pawn, "BP_Guard_Lvl_5_Radiation_C", false, false, false).kind == rules::PawnKind::Creature,
              "a real radiation guard (the pet's own class, game-spawned) is still a legal target");

        // Corpses and scenery.
        Check(classify(pawn, "BP_PrisonerCorpse_C", false, false, false).kind == rules::PawnKind::Corpse,
              "a corpse blueprint is not a target");
        Check(classify(pawn, "BP_GuardTower_02_C", false, false, false).kind != rules::PawnKind::Creature,
              "a guard tower is not a combat target");
        Check(classify(pawn, "Default__BP_Boar_C", false, false, false).kind == rules::PawnKind::Unknown,
              "a class default object is not a target");

        // Prey, including the zombie/animal distinction the scoring depends on.
        Check(classify(pawn, "BP_Zombie_Hospital_Normal_C", false, false, false).kind == rules::PawnKind::Creature,
              "a zombie is a creature");
        Check(classify(pawn, "BP_Boar_", false, false, false).kind == rules::PawnKind::Creature,
              "an animal is a creature");
        Check(rules::IsZombieClass("BP_Zombie2_C") && rules::IsZombieClass("BP_Halloween_Puppet_C"),
              "zombie/puppet blueprints are recognised for the score preference");
        Check(!rules::IsZombieClass("BP_Boar_"),
              "an animal is not scored as a zombie -- but it is still a legal target");

        // The exclusion set (pet, owner, controller, weapon, other pets) wins over everything.
        std::unordered_set<void*> excluded{pawn};
        Check(rules::ClassifyFromEvidence(pawn, "BP_Prisoner_C", true, false, false, excluded, kPetClass).kind ==
                  rules::PawnKind::Pet,
              "the exclusion set is applied before the player test");

        // Name normalisation: the engine's own blueprint names carry stray characters.
        Check(rules::SameClassName("BP_Boar_", "BP_Boar_C"),
              "'_C' and trailing separators do not make two names different");
        Check(!rules::SameClassName("BP_Boar_C", "BP_Boar2_C"), "different classes stay different");
    }

    // --- zero-argument UFunctions must be callable -------------------------------
    //
    // This decides whether Params accepts a function whose ParmsSize is 0. Getting it wrong is
    // not cosmetic: while it was wrong, `Prisoner::Revive` and `Prisoner::Server_DropItemFromHands`
    // -- both ParmsSize 0 on the live build, per the REVIVE-SURVEY and the CONTROL-SURFACE dump --
    // were found and then silently skipped by every `if (!params.Valid()) continue;` in the tree.
    // That is why `#宠物上交` reported "drop fn called=no" for a function that demonstrably
    // exists, and why the rescue could never wake anyone.
    //
    // The predicate is pure, so the whole truth table is testable here; the engine half that reads
    // the two fields needs a live process and cannot be.
    {
        // The case that MUST be accepted: no arguments, no property chain, a real UFunction.
        Check(pet::ue4::DescribesZeroArgumentFunction(0, /*hasChildProperties=*/false, /*isFunctionObject=*/true),
              "a real UFunction with ParmsSize 0 and no property chain is a zero-argument function");

        // The case that MUST be refused: a misread ParmsSize offset also reports 0, but the
        // parameter chain is still there. Accepting it hands the engine a block that is too
        // small -- that is heap corruption, not a failed call.
        Check(!pet::ue4::DescribesZeroArgumentFunction(0, /*hasChildProperties=*/true, /*isFunctionObject=*/true),
              "ParmsSize 0 WITH a property chain is a misread offset, not a zero-argument function");

        // A name match that is really a property must never be invoked.
        Check(!pet::ue4::DescribesZeroArgumentFunction(0, /*hasChildProperties=*/false, /*isFunctionObject=*/false),
              "an object that is not a UFunction is refused even when both fields look empty");

        // Functions with real parameters are none of this rule's business; claiming them would
        // hand them an empty block.
        Check(!pet::ue4::DescribesZeroArgumentFunction(1, false, true),
              "ParmsSize 1 (a bool return value) is not a zero-argument function");
        Check(!pet::ue4::DescribesZeroArgumentFunction(32, false, true),
              "a 32-byte struct parameter is not a zero-argument function");
    }

    // --- which swing becomes the pet's attack animation ---------------------------
    //
    // The operator's report was "武士刀砍一会还是会消失" -- the katana stops being used. One real
    // cause was this rule: `isBlade` used to be answered from what the SWINGING PAWN CARRIED, and
    // the guard's katana is an attached mesh that outlives the animation. So when the engine
    // switched the pet to Boxing montages at 23:52:59 (live log, `2H_Sword_MeleeSwing*` ->
    // `Boxing_L3_*`, blade mesh still attached), every subsequent punch still counted as a blade
    // swing and therefore satisfied "newest wins" -- replacing the katana template and storing
    // itself as isBlade=true. After that the blade flag protected nothing.
    //
    // The caller now folds the montage into `candidateIsBlade`; what is pinned here is the
    // ordering rule, including the case that regressed.
    {
        using pet::game::hooks::BetterMeleeTemplate;
        using pet::game::hooks::MeleeTemplateChoice;

        const MeleeTemplateChoice nothing;  // not captured yet

        Check(BetterMeleeTemplate(nothing, /*candidateIsBlade=*/false, /*fromExecution=*/false),
              "the first swing seen is stored even when it is not a blade swing");
        Check(BetterMeleeTemplate(nothing, true, true), "the first swing seen is stored when it is a blade swing");

        const MeleeTemplateChoice blade{/*captured=*/true, /*isBlade=*/true, /*fromExecution=*/true};
        const MeleeTemplateChoice punch{/*captured=*/true, /*isBlade=*/false, /*fromExecution=*/true};

        // The regression itself: a Boxing action -- however recent, however executed -- must never
        // displace a katana template. This is the assertion that would have caught the live bug.
        Check(!BetterMeleeTemplate(blade, /*candidateIsBlade=*/false, /*fromExecution=*/true),
              "a non-blade swing never replaces a blade template (the case that made the pet punch "
              "while holding a katana)");
        Check(!BetterMeleeTemplate(blade, false, false),
              "a merely-requested non-blade swing does not replace a blade template either");

        // A blade swing always wins its way in -- that is the operator's actual request.
        Check(BetterMeleeTemplate(punch, /*candidateIsBlade=*/true, /*fromExecution=*/false),
              "a blade swing replaces a non-blade template");
        Check(BetterMeleeTemplate(nothing, true, false), "a blade swing is stored when nothing is stored yet");

        // Same kind, different provenance: the action the engine EXECUTED is the better template,
        // in both directions. A merely-requested blade swing does not displace an executed one.
        const MeleeTemplateChoice bladeRequested{true, true, false};
        Check(BetterMeleeTemplate(bladeRequested, /*candidateIsBlade=*/true, /*fromExecution=*/true),
              "between blade swings, an executed action beats a merely requested one");
        Check(!BetterMeleeTemplate(blade, /*candidateIsBlade=*/true, /*fromExecution=*/false),
              "between blade swings, a merely requested action does not displace an executed one");

        // Same kind, same provenance: the newest wins. This is the last clause, and the one that
        // let the Boxing action through when `isBlade` was answering the wrong question.
        Check(BetterMeleeTemplate(blade, /*candidateIsBlade=*/true, /*fromExecution=*/true),
              "between equally-executed blade swings, the newest wins");
        const MeleeTemplateChoice punchRequested{true, false, false};
        Check(BetterMeleeTemplate(punchRequested, /*candidateIsBlade=*/false, /*fromExecution=*/false),
              "between equally-requested non-blade swings, the newest wins");
    }

    // --- "is this asset a blade?" has exactly one answer --------------------------
    //
    // Three callers ask it: whether a swing counts as a blade swing, whether a mesh component is
    // exempt from the mod's "hide the guard's own gun" pass, and whether a component is the pet's
    // own weapon. The middle one can DESTROY what it matches, so a wrong answer there removes the
    // katana the operator is looking at -- and it used to be written out as a private blocklist
    // that fails open. The live path it must never misjudge is the pet's own katana:
    // '/Game/ConZ_Files/Models/Weapons/Melee_Weapons/Blades/Katana/SM_KatanaSpecial.SM_KatanaSpecial'
    // (PETMESH/COMPONENTS dump, PetMod_20260921_234642.log lines 133 and 378).
    {
        using pet::game::hooks::LooksLikeBladeAsset;

        // The object the operator watches. Must be a blade, in both cases the pak uses.
        Check(LooksLikeBladeAsset("/Game/ConZ_Files/Models/Weapons/Melee_Weapons/Blades/Katana/"
                                  "SM_KatanaSpecial.SM_KatanaSpecial"),
              "the pet's own katana asset is recognised as a blade");
        Check(LooksLikeBladeAsset("/Game/ConZ_Files/Items/Weapons/New_Melee/2H_Katana1.2H_Katana1_CP"),
              "the katana item the pet holds in _itemInHands is recognised as a blade");

        // The swings the pet actually plays: these are what the template rule compares.
        Check(LooksLikeBladeAsset("/Game/ConZ_Files/Characters/Prisoner/Animations3/Melee/2_Handed/"
                                  "2H_Sword_MeleeSwing3_Montage.2H_Sword_MeleeSwing3_Montage"),
              "the katana swing montage is recognised as a blade");
        Check(LooksLikeBladeAsset("SM_Machete_01"), "a machete leaf name is a blade");
        Check(LooksLikeBladeAsset("SM_Sledgehammer"), "a sledgehammer is a blade for this purpose");

        // The rifle the suppression pass exists to hide. This one MUST NOT be exempt, or the gun
        // comes back; and it must not be confused with the katana above.
        Check(!LooksLikeBladeAsset("/Game/ConZ_Files/Models/Weapons/M1_Garand/SK_M1_Garand"),
              "the guard's rifle is NOT a blade -- it is the thing that pass is supposed to hide");

        // The regression that motivated sharing the definition: the boxing montage must not be a
        // blade, or the engine's unarmed animation would be allowed to become the pet's
        // katana template all over again.
        Check(!LooksLikeBladeAsset("/Game/ConZ_Files/Characters/Prisoner/Animations3/Boxing/L3/Punches/"
                                   "Boxing_L3_Jab_Head_Montage.Boxing_L3_Jab_Head_Montage"),
              "the boxing montage is NOT a blade");

        // Case-insensitivity: the mod has been bitten by '/Weapons/' vs '/weapons/' before.
        Check(LooksLikeBladeAsset("/game/conz_files/models/weapons/melee_weapons/blades/katana/sm_katanaspecial"),
              "the blade test is case-insensitive, like the folder compare it sits beside");
        Check(!LooksLikeBladeAsset(""), "an empty asset path is not a blade");
    }

    std::printf("\n=== %s (%d failure%s) ===\n", g_failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED", g_failures,
                g_failures == 1 ? "" : "s");
    pet::log::Shutdown();
    return g_failures == 0 ? 0 : 1;
}
