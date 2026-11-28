// 单测专用：通行证"发物品"那一步的替身。
//
// 为什么需要它：GrantPendingLevel（pet/battle_pass.cpp，属于 pet_core）要调
// battle_pass::SpawnBattlePassItem，而真正的实现在 pet/battle_pass_grant.cpp ——
// 它要调 BagManager::SpawnItemOnGround，属于 DLL 目标，单测目标链接不到。
// battle_pass.cpp 属于 pet_core、只编译一次，"用宏把它换掉"是做不到的（宏管不到库里
// 已经编好的目标文件），所以这个文件**只被加进测试目标**，用同一个宏提供那个符号。
//
// 它刻意什么都不做，只回答 0 件 —— 也就是"这个类在当前进程里没加载、所以跳过了这一行"，
// 而这正是真实世界里类名写错时发生的事。测试因此仍然能覆盖真正的重点：**发放失败时
// 状态怎么记**（不能重复发、不能把整个升级弄失败、日志里要有 Warn），
// 而"引擎真的生成了一件物品"需要一台跑着的服务器，不可能在单测里假造。
#ifdef PET_BATTLE_PASS_ITEM_STUB

#include "pet/battle_pass.h"

#include <string>

namespace pet::battle_pass {

int SpawnBattlePassItem(const game::PlayerRef& player, const std::string& itemClass, int count,
                        const std::string& reason) {
    (void)player;
    (void)itemClass;
    (void)count;
    (void)reason;
    return 0;
}

}  // namespace pet::battle_pass

#endif  // PET_BATTLE_PASS_ITEM_STUB
