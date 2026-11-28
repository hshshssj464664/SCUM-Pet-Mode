// Attack speed: the one number that decides how fast the pet's melee animation plays.
//
// This lives in its own translation unit, apart from hooks.cpp, for a reason that is worth
// stating: the rule has to be callable by the unit test, and the test cannot link the DLL. The
// arithmetic of "make the pet swing faster" is therefore ordinary, engine-free code that behaves
// identically in the test executable and inside the running server -- which is the only way a
// test can say anything about what the server will do.
//
// Where the number is applied: a melee action carries its own PlayRate (float, +16), and the
// engine plays the montage at that rate, so the PlayRate inside the action the pet swings IS the
// attack speed. The ProcessEvent watcher (game/hooks.cpp) reads it, scales it here, and writes it
// back into the argument block the engine is about to read.
#include "game/melee_play_rate.h"

#include "core/config.h"

namespace pet::game::hooks {

// The value this mod shipped with before Pet.MeleePlayRateMultiplier existed. It is still the
// answer whenever the config leaves the key at 0, so the old behaviour is always one number away
// and no operator has to remember what the constant used to be.
namespace {
constexpr float kBuiltInMeleePlayRateMultiplier = 1.6f;
}  // namespace

float ConfiguredMeleePlayRateMultiplier() {
    return static_cast<float>(::pet::config::Get().pet.meleePlayRateMultiplier);
}

float PetMeleePlayRateMultiplier() {
    const float configured = ConfiguredMeleePlayRateMultiplier();
    return configured > 0.0f ? configured : kBuiltInMeleePlayRateMultiplier;
}

float ScaleMeleePlayRate(float baseRate, float multiplier) {
    // Every comparison is written so that a NaN falls through to "leave it alone": NaN fails both
    // > and <, and the value being tested came out of engine memory, where an uninitialised float
    // is a real possibility. A NaN handed back to the engine would blank the animation.
    //
    // The bounds are the live code's own: below 0.01 or at/above 10.0 is not a PlayRate, it is a
    // zeroed argument block or an unrelated word that happens to sit at +16, and multiplying THAT
    // by 1.6 would be a silent corruption dressed up as a speed-up.
    if (!(baseRate > 0.01f) || !(baseRate < 10.0f)) return baseRate;
    if (!(multiplier > 0.0f)) return baseRate;
    return baseRate * multiplier;
}

}  // namespace pet::game::hooks
