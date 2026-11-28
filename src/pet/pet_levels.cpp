#include "pet/pet.h"

#include <algorithm>
#include <format>
#include <string>

#include "core/config.h"
#include "core/log.h"
#include "pet/battle_pass.h"

namespace pet::pet {
namespace {

// 通行证的 StatBonus 是"该等级及更高等级"的常驻加成，组合方式是明确的**加法**：
//
//     生效值 = clamp( 等级表那一行的值 + Σ(所有 level <= 当前等级 的 StatBonus.Amount) )
//
// （battle_pass.h 顶部有完整说明）。三处取值都走这里，所以"加成怎么叠加"只有一个答案。
//
// 每次调用都要读配置里的整张奖励表 —— 升级、召唤、每次模式解析各几次，一张最多 200 行的表
// 在这个量级上不值得缓存，而**缓存正是这类"配置改了但生效值没变"问题的来源**。
double WithBonus(double base, battle_pass::StatKind stat, int level) {
    const auto& rewards = config::Get().battlePass.rewards;
    if (rewards.empty()) return base;  // 没配通行证时一个字节都不多算
    const double bonus = battle_pass::AccumulatedBonus(stat, level, rewards);
    return bonus == 0.0 ? base : base + bonus;
}

}  // namespace

double ScaleForLevel(int level) {
    const auto& cfg = config::Get();
    if (!cfg.IsValidLevel(level)) return WithBonus(cfg.LevelFor(1).scale, battle_pass::StatKind::kScale, 1);
    return WithBonus(cfg.LevelFor(level).scale, battle_pass::StatKind::kScale, level);
}

double DamageMultiplierForLevel(int level) {
    const auto& cfg = config::Get();
    if (!cfg.IsValidLevel(level)) {
        return WithBonus(cfg.LevelFor(1).damageMult, battle_pass::StatKind::kDamageMult, 1);
    }
    return WithBonus(cfg.LevelFor(level).damageMult, battle_pass::StatKind::kDamageMult, level);
}

double SpeedMultiplierForLevel(int level) {
    const auto& cfg = config::Get();
    if (!cfg.IsValidLevel(level)) {
        return WithBonus(cfg.LevelFor(1).speedMult, battle_pass::StatKind::kSpeedMult, 1);
    }
    return WithBonus(cfg.LevelFor(level).speedMult, battle_pass::StatKind::kSpeedMult, level);
}

config::GlobalTuning EffectiveTuning(int level) {
    const auto& cfg = config::Get();
    if (cfg.battlePass.rewards.empty()) return cfg.tuning;

    config::GlobalTuning out = cfg.tuning;
    const battle_pass::StatBonuses bonuses = battle_pass::BonusesForLevel(level, cfg.battlePass.rewards);
    if (!bonuses.Any()) return out;

    // 两个厘米量级的加成，夹在与 config::Sanitize 同一对区间里 —— 生效值的上限不是洁癖：
    // 一份 +100000 的配置会让宠物跑出地图去找一个根本不存在的目标。夹的时候记一条 Warn，
    // 因为运营在面板上看到的数字和这里生效的数字会不一样。
    if (bonuses.maxDistance != 0.0) {
        const double raw = out.maxDistance + bonuses.maxDistance;
        out.maxDistance = std::clamp(raw, 200.0, 100000.0);
        if (raw != out.maxDistance) {
            log::Warn("BattlePass: level {} MaxDistance bonus {}{:.0f} -> {:.0f} was clamped to {:.0f}",
                      level, bonuses.maxDistance >= 0 ? "+" : "", bonuses.maxDistance, raw, out.maxDistance);
        }
    }
    if (bonuses.sightRadius != 0.0) {
        const double raw = out.sightRadius + bonuses.sightRadius;
        out.sightRadius = std::clamp(raw, 100.0, 60000.0);
        if (raw != out.sightRadius) {
            log::Warn("BattlePass: level {} SightRadius bonus {}{:.0f} -> {:.0f} was clamped to {:.0f}",
                      level, bonuses.sightRadius >= 0 ? "+" : "", bonuses.sightRadius, raw, out.sightRadius);
        }
    }
    return out;
}

int MaxLevel() { return config::Get().MaxLevel(); }

bool IsValidLevel(int level) { return config::Get().IsValidLevel(level); }

}  // namespace pet::pet
