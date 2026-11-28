// Which live swing becomes the pet's attack animation.
//
// This lives in its own translation unit, apart from hooks.cpp, for the reason the whole project
// keeps its rules apart from its engine code: the rule has to be callable by the unit test, and
// the test cannot link the DLL.
//
// It earned a file of its own because it has already gone wrong once, and the way it went wrong
// is the kind that cannot be seen in a log. The mod's rule was "a bladed swing beats a non-bladed
// one", and `bladed` was answered by looking at what the SWINGING PAWN WAS CARRYING. On the live
// server those two questions come apart:
//
//   * the guard's katana is not in `_itemInHands` (measured: that property is null on the guard),
//     it is an attached mesh component whose asset survives whatever the animation does;
//   * at 23:52:59 the engine switched the pet's melee action from '2H_Sword_MeleeSwing2/3_Montage'
//     to 'Boxing_L3_Jab/Cross_Head_Montage' and never switched back, while that blade mesh was
//     still attached.
//
// So from that moment every swing was classified "blade" and every swing therefore satisfied the
// "newest wins" clause: the Boxing action replaced the katana template and was stored as
// `isBlade = true`. The blade flag then protected nothing, and the pet — which the operator can
// see still holding a katana — animated as if it were empty-handed. The operator reported exactly
// that, twice: "武士刀砍一会还是会消失".
//
// The fix is in the caller (game/hooks.cpp), which now folds the swing's own montage into
// `candidateIsBlade`. This file holds the ordering rule itself so the case above is pinned by a
// test rather than by a comment.
#include "game/melee_template.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace pet::game::hooks {

bool LooksLikeBladeAsset(std::string_view assetPath) {
    // Lower-cased copy: the pak mixes cases ("SM_KatanaSpecial" vs "sm_katana"), and the mod
    // has been bitten by a case-sensitive compare before (see pet_manager.cpp's note on
    // "/Weapons/" vs "/weapons/").
    std::string lower;
    lower.reserve(assetPath.size());
    for (char c : assetPath) {
        lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c));
    }

    // The folder the pak puts melee content in, plus the individual weapon words. Kept as a
    // list rather than a single test because SCUM's asset names are not consistent: the pet's
    // katana is `.../Melee_Weapons/Blades/Katana/SM_KatanaSpecial`, while a machete or a
    // sledgehammer only announces itself in the leaf name.
    for (const char* marker : {"melee_weapons", "blade", "katana", "machete", "sword", "knife",
                               "cleaver", "axe", "sledge", "spear", "shovel", "bat_"}) {
        if (lower.find(marker) != std::string::npos) return true;
    }
    return false;
}

bool BetterMeleeTemplate(const MeleeTemplateChoice& current, bool candidateIsBlade,
                         bool candidateFromExecution) {
    // 1. Nothing stored yet: take it.
    if (!current.captured) return true;

    // 2. A blade swing beats a non-blade one -- and a non-blade swing can NEVER displace a blade
    //    one. This is the clause the operator asked for, and it is deliberately unconditional:
    //    a kick is not an upgrade on a sword at any recency or any provenance.
    if (candidateIsBlade != current.isBlade) return candidateIsBlade;

    // 3. Same kind: an action the engine actually EXECUTED beats one it merely received. The
    //    executed payload is the one the engine itself acted on, so it is the better template.
    if (candidateFromExecution != current.fromExecution) return candidateFromExecution;

    // 4. Same kind, same provenance: the newest wins.
    return true;
}

}  // namespace pet::game::hooks
