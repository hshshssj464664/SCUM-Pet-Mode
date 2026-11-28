// 通行证"发物品"那一步的引擎实现 —— **这个文件属于 DLL 目标，不属于 pet_core**。
//
// 为什么单独一个文件：pet/battle_pass.cpp 属于 pet_core（单测直接链接它），而生成物品要调
// game::SpawnItemOnGround（属于 DLL 目标）。让 pet_core 去引用一个 DLL 目标里的符号，链接
// 四个测试目标时会全部失败 —— 这正是当初把 affection.cpp / affection_feed.cpp 拆开的原因，
// 这里沿用同一套分法。
//
// 于是"发物品"只有这一层转交：
//
//     纯逻辑（pet_core）  ->  SpawnBattlePassItem（本文件）  ->  game::SpawnItemOnGround
//
// 单测目标用 tests/battle_pass_item_stub.cpp 提供同一个符号的替身，所以整条
// "升级 -> 选行 -> 排队 -> 领取 -> 记账"的链路在离线状态下依然能被测到。
//
// 2026-09-22 回滚：原来转发给 `bag::BagManager::SpawnItemOnGround`（背包模块里的那个出口）。
// 背包/口袋/上交整套被删掉之后，这个原语搬到了 `game/player_item.cpp`，实现一个字没改。
#include "pet/battle_pass.h"

#include <string>

#include "game/player_item.h"

namespace pet::battle_pass {

int SpawnBattlePassItem(const game::PlayerRef& player, const std::string& itemClass, int count,
                        const std::string& reason) {
    // 一行转发。所有防复制的规矩都在 game::SpawnItemOnGround 里，而且只有那一处：
    //   * 只按**已经加载过**的类生成（不做任何按需加载 —— 那条路有崩溃史）；
    //   * 生成之后逐个 IsValidObject 校验，"调用了生成"不等于"生成了"；
    //   * 不碰枪套、不碰存档槽位、不按记录重建任何已经存在的东西。
    return game::SpawnItemOnGround(player, itemClass, count, reason);
}

}  // namespace pet::battle_pass
