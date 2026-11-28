// Classification rules for "may the pet attack this pawn?" -- the pure half.
//
// WHY THIS FILE EXISTS, AND WHY IT IS HEADER-ONLY.
//
// The pet is a spawned BP_Guard_Lvl_5_Radiation_C, and with its team id set to the owner's
// the game's own guard brain does the fighting. That brain picks its own target. The only
// defence the mod has is to classify every pawn it can see and to make sure a PLAYER can
// never be on the receiving end -- so the classification has to be a named, testable
// decision instead of a substring test buried in a 4600-line tick.
//
// The rules below are name-only and touch no engine state, so they are unit-tested by
// tests/test_discovery.cpp in a process with no game in it. The reflection half -- asking a
// pawn for its controller -- lives in actor.cpp next to the other engine helpers.
//
// CLASS NAMES ARE EVIDENCE, NOT GUESSWORK. Every name below was read out of this server's
// own logs (analysis/livelogs/PetMod_20260920_180135.log, analysis/logs/cur.log):
//
//   player pawn     'BP_Prisoner_C'              (NEARBY / OVERLAP / CONTROL-SURFACE lines)
//   player ctrl     'BP_ConZPlayerController_C'  (CONTROL-SURFACE controller, 21:19:59.748)
//                   derived from 'ConZPlayerController' -> 'PlayerController' (same dump)
//   the pet         'BP_Guard_Lvl_5_Radiation_C' (MELEE-WATCH: template <- live execution)
//   creatures       'BP_Zombie_Hospital_Normal_C', 'BP_Boar_', 'BP_Wolf_C',
//                   'BP_Zombie_Civilian_*', 'BP_Zombie_Military_*', 'BP_Zombie_SuicideVest_'
//                   (APPEARANCE-LIVE surveys), 'BP_Drifter_Lvl_1_C' (admin SpawnArmedNPC)
//   corpse          'BP_PrisonerCorpse_C'        (APPEARANCE-LIVE survey)
//
// The shipwreck from the earlier attempts is that a PRISONER is not a player: SCUM spawns
// wild 'BP_Drifter_*' NPCs that look like prisoners and are legitimate prey, and the mod's
// own admin command spawned exactly one of those during the session above. Nothing in this
// file classifies by "the name says Prisoner".
#pragma once

#include <string>
#include <string_view>
#include <unordered_set>

namespace pet::game::rules {

// What a pawn is, as far as "may the pet attack it" is concerned.
enum class PawnKind {
    Unknown,   // could not be classified -- never engaged
    Player,    // driven by a player controller: the owner, or any other player
    Creature,  // a valid target: zombie, animal, wild NPC
    Pet,       // a pawn this mod owns (including duplicates and the class keeper)
    Corpse,    // a dead body pawn; the mod's own corpse handling covers the rest
};

inline const char* PawnKindName(PawnKind kind) {
    switch (kind) {
        case PawnKind::Player:   return "player";
        case PawnKind::Creature: return "creature";
        case PawnKind::Pet:      return "pet";
        case PawnKind::Corpse:   return "corpse";
        case PawnKind::Unknown:  break;
    }
    return "unknown";
}

// --- name-only predicates ---------------------------------------------------

// "Corpse" catches BP_PrisonerCorpse_C. The zombie body blueprints themselves vanish
// rather than turning into a corpse pawn, so this is a small list on purpose: an
// over-broad rule here is what makes a pet stand still next to a living target.
inline bool IsCorpseClass(std::string_view className) {
    return className.find("Corpse") != std::string_view::npos;
}

// Zombies and puppet blueprints. Used for the SCORE preference only (a zombie beats an
// animal at the same distance) -- never as a filter, because the pet must still attack a
// boar or a wolf when there is no zombie around.
inline bool IsZombieClass(std::string_view className) {
    return className.find("Zombie") != std::string_view::npos ||
           className.find("Puppet") != std::string_view::npos;
}

// Blueprints that exist in the world but are not characters at all. They reach this
// decision only if the engine ever hands them to the pawn snapshot, and burning a pet's
// attack on a wind turbine or a flag would read as "the pet attacks scenery".
inline bool IsNonCombatantClass(std::string_view className) {
    for (const std::string_view fragment :
         {"Corpse", "Drone", "Tower", "Turret", "Bike", "Car", "Minigame", "Corridor", "Window", "Door",
          "Flag", "Lift", "Volume", "Debris", "Wreck", "Building", "Vehicle"}) {
        if (className.find(fragment) != std::string_view::npos) return true;
    }
    return false;
}

// Same comparison the rest of the mod uses for blueprint names: "BP_Boar__123" and
// "BP_Boar_C" are the same class, and the engine's own name for a loaded blueprint can carry
// a stray character ("BP_Drifter_Lvl_1_C$" appears in the live log).
inline bool SameClassName(std::string_view a, std::string_view b) {
    auto normalize = [](std::string_view name) {
        // The engine appends "_C" to a blueprint-generated class, and the live log shows stray
        // separators on top of it ("BP_Drifter_Lvl_1_C$", "BP_Boar_"). The loose characters are
        // stripped FIRST and "_C" after: the other order misses "BP_Boar_", whose last two
        // characters are "r_" and not "_C", so it kept its underscore and compared unequal to
        // "BP_Boar_C". With this order all three of "BP_Boar_", "BP_Boar_C" and "BP_Boar__123"
        // come out as "BP_Boar".
        while (!name.empty() && (name.back() == '_' || name.back() == '$' || name.back() == '.')) {
            name.remove_suffix(1);
        }
        if (name.size() > 2 && name.substr(name.size() - 2) == "_C") name.remove_suffix(2);
        // Trailing separators again, for a name that ends "_C_" (strip order leaves one behind).
        while (!name.empty() && (name.back() == '_' || name.back() == '$' || name.back() == '.')) {
            name.remove_suffix(1);
        }
        return name;
    };
    return normalize(a) == normalize(b);
}

// Should the pet leave this pawn alone purely on the strength of its class name?
// `petClassName` is the class this mod spawns (PetMod.json Pet.PetClassPath), so the
// duplicate-guard pawns and the loader zombie that carries the pet's own class are
// excluded from combat -- they are the mod's own furniture, not prey.
inline bool IsIgnorableClass(std::string_view className, std::string_view petClassName) {
    if (className.empty()) return true;
    if (className.rfind("Default__", 0) == 0) return true;
    if (IsCorpseClass(className)) return true;
    if (IsNonCombatantClass(className)) return true;
    if (!petClassName.empty() && SameClassName(className, petClassName)) return true;
    return false;
}

// --- the decision -----------------------------------------------------------

struct PawnClass {
    PawnKind    kind = PawnKind::Unknown;
    // Why the mod believes it. Short and printable; used in the log line.
    std::string reason;
    // The pawn's own class name ("BP_Prisoner_C", "BP_Zombie_Hospital_Normal_C").
    std::string className;
};

// The decision itself: member/owner/pet bookkeeping first, then the name rules, then
// "anything left is a creature".
//
// `playerControlled` is the answer from the reflection half (actor.cpp): the pawn is
// driven by a player controller. It is passed IN rather than computed here so this
// function stays free of engine state and can be unit-tested.
inline PawnClass ClassifyFromEvidence(void* pawn, std::string className, bool playerControlled, bool forPlayer,
                                      bool forPet, const std::unordered_set<void*>& excluded,
                                      std::string_view petClassName) {
    PawnClass out;
    out.className = std::move(className);

    if (pawn == nullptr) {
        out.kind = PawnKind::Unknown;
        out.reason = "null pawn";
        return out;
    }
    if (excluded.count(pawn) != 0) {
        // The pet itself, its owner, its controller, its weapon, its skin, every other pet
        // and every other pet's owner. AcquireTarget builds this set before it does anything
        // else precisely because the owner's-target shortcut used to bypass it.
        out.kind = PawnKind::Pet;
        out.reason = "this mod owns it (pet/owner/weapon/skin list)";
        return out;
    }
    if (forPlayer) {
        out.kind = PawnKind::Player;
        out.reason = "it IS the pet's owner";
        return out;
    }
    if (playerControlled) {
        out.kind = PawnKind::Player;
        out.reason = "driven by a player controller";
        return out;
    }
    if (out.className.empty()) {
        out.kind = PawnKind::Unknown;
        out.reason = "no class name";
        return out;
    }
    if (out.className.rfind("Default__", 0) == 0) {
        out.kind = PawnKind::Unknown;
        out.reason = "class default object, not an instance";
        return out;
    }
    // A pawn carrying the mod's own pet class is one of the mod's own (a duplicate the
    // SweepDuplicatePets pass hides, or the loader zombie kept as the class keeper). The
    // live log shows both: 'Loader zombie found in the newly created objects: ...
    // BP_Guard_Lvl_5_Radiation_C_2147333887' and 'adopting it as the class keeper'.
    if (forPet) {
        out.kind = PawnKind::Pet;
        out.reason = "it is the pet itself";
        return out;
    }
    // NOT a class rule, deliberately, and `petClassName` is therefore unused here.
    //
    // The obvious next line would be "same class as the pet -> not a target", and it is
    // WRONG on this server: the pet is a BP_Guard_Lvl_5_Radiation_C, a class the GAME also
    // spawns in the radiation zone. That rule would make the pet refuse to defend its owner
    // from a real radiation guard -- in exactly the area this pet's own class comes from.
    // The instances the rule was meant to cover are already handled better: every pet this mod
    // owns, its owner, its weapon and its skin are in `excluded` by POINTER above, and the
    // loader zombie kept as the class keeper is parked inert by SweepDuplicatePets.
    (void)petClassName;
    if (IsCorpseClass(out.className)) {
        out.kind = PawnKind::Corpse;
        out.reason = "corpse blueprint";
        return out;
    }
    if (IsNonCombatantClass(out.className)) {
        out.kind = PawnKind::Unknown;
        out.reason = "not a combatant blueprint";
        return out;
    }
    // Everything else is prey: this is deliberately a permissive default, because a pet
    // that refuses to attack something new is the failure mode the operator reported most
    // often ("还是不会主动攻击僵尸就在我脸上").
    out.kind = PawnKind::Creature;
    out.reason = IsZombieClass(out.className) ? "zombie/puppet blueprint" : "NPC/animal blueprint";
    return out;
}

// The one-line summary used by the TargetFilter log lines.
inline std::string DescribeClassification(const PawnClass& info) {
    return std::string(PawnKindName(info.kind)) + " (" + info.reason + ")";
}

}  // namespace pet::game::rules
