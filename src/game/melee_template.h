// Which live swing becomes the pet's attack animation. Engine-free, and unit-tested.
//
// Declared in its own header, apart from hooks.h, for the same reason game/melee_play_rate.h is:
// the rule has to be callable by the unit test, and the test cannot link the DLL. See
// melee_template.cpp for why this particular rule earned its own file.
#pragma once

#include <string_view>

namespace pet::game::hooks {

// Does this asset path name a melee/blade weapon rather than a firearm?
//
// **One definition, used by three callers, on purpose.** It decides
//   * whether a swing counts as a blade swing (the template rule below),
//   * whether a mesh component is exempt from the mod's "hide the guard's own gun" pass
//     (pet_manager.cpp -- a blocklist there once blanked the pet's katana),
//   * whether a component the mod is watching is the pet's own weapon.
// Two copies of "is this a blade" would drift, and the failure mode of the drift is that the
// mod hides or destroys the katana the operator can see.
[[nodiscard]] bool LooksLikeBladeAsset(std::string_view assetPath);

// The pet's currently stored melee animation, as the ordering rule needs to see it.
struct MeleeTemplateChoice {
    bool captured = false;       // is there a template at all yet?
    bool isBlade = false;        // is the stored one a blade swing?
    bool fromExecution = false;  // did the engine itself execute it (rather than merely receive it)?
};

// True when the candidate swing should replace the stored one.
//
// The operator's rule, verbatim: "带刀的情况下那就把攻击动画换成砍僵尸" -- when a blade is in play,
// the pet swings a blade. Quality first, recency second:
//
//   1. the first swing seen is stored (there is nothing to compare against);
//   2. a blade swing beats a non-blade one, always;
//   3. between equals, an action the ENGINE EXECUTED beats one it merely received;
//   4. between equals again, the newest wins.
//
// `candidateIsBlade` must already fold in BOTH halves of "is this a blade swing?" -- what the
// holder is carrying AND what montage the swing actually plays. Passing only the first half is
// the mistake this function exists to make impossible to repeat: an engine-built Boxing action
// from a pawn that still had its katana mesh attached was classified as `isBlade`, so it replaced
// the katana template (clause 4), was stored with `isBlade = true`, and every later swing of the
// pet animated unarmed while the operator watched for a katana that never swung again.
[[nodiscard]] bool BetterMeleeTemplate(const MeleeTemplateChoice& current, bool candidateIsBlade,
                                       bool candidateFromExecution);

}  // namespace pet::game::hooks
