// Attack speed: how the pet's melee PlayRate is scaled. Engine-free, and unit-tested.
//
// Declared in its own header so the test executable can reach the rule without pulling in
// hooks.h -- which drags in the whole engine-facing surface -- and without linking the DLL.
#pragma once

namespace pet::game::hooks {

// The multiplier straight out of the config: Pet.MeleePlayRateMultiplier. 0 (or less) means
// "unset", which is why the caller wants PetMeleePlayRateMultiplier() instead of this.
float ConfiguredMeleePlayRateMultiplier();

// The multiplier actually used for a swing: the configured one, or the mod's built-in 1.6f when
// the config leaves the key at 0. Read fresh on every swing, so #重载宠物配置 retunes attack speed
// with no restart.
float PetMeleePlayRateMultiplier();

// The scaling itself. Returns `baseRate` unchanged when it is not a plausible PlayRate (a zeroed
// block, a garbage word, a NaN) or when the multiplier is not a usable number, so a swing that
// cannot be scaled goes out exactly as the engine produced it rather than corrupted.
float ScaleMeleePlayRate(float baseRate, float multiplier);

}  // namespace pet::game::hooks
