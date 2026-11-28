// 围绕**主人的真物品 actor** 的两个原语：生成一件、从手里拿走并销毁一件。
//
// 这两个原语在新项目被回滚掉之后仍然需要，各有唯一的调用方：
//
//   * `SpawnItemOnGround` —— 通行证（BattlePass）发物品奖励。它必须走"生成 + 逐个校验"这条
//     防复制的路（见函数上方注释），不能改成"塞进谁的口袋"。
//   * `ConsumeHeldItem` —— 复活（凤凰针）付账。**回滚之后针是从主人手里拿的**，不是从宠物
//     口袋里扣的（宠物口袋/上交那套已经删掉了）。所以这个原语必须自己完成"确认真的离开了他
//     的手"这一整套判据；判据本身在 game/item_rules.h（纯函数，有单元测试）里。
//
// 两条纪律写在最前面，改这个文件之前先读它们：
//
//   1. **绝不调用 `RemoveItemFromHands`**。它把东西收进 SCUM 自己的枪套槽位，游戏会持久化
//      并在下次登录时重建 —— 那是本项目三次复制事故的成因。只走掉落路径。
//   2. **销毁这件事在这台 build 上读数不可信**（`IsValidObject` 分不清"已销毁等 GC"和
//      "没销毁"）。所以销毁失败不靠猜：要么排重试，要么按需求走**外部接口**
//      （游戏自己的 `DestroyAllItemsWithinRadius`）。
#pragma once

#include <string>

#include "game/player.h"

namespace pet::game {

// 在主人身前生成 `count` 件真实物品（通行证发奖）。返回**真正生成成功**的件数。
// 只认已经加载的类；生成失败就如实少给，绝不换一条路（换哪条都是复制）。
int SpawnItemOnGround(const PlayerRef& player, const std::string& itemClass, int count,
                      const std::string& reason);

// 主人手里那件东西是否命中 `hint`（不区分大小写的子串，类路径/短名都认）。
// 命中时把那一件的**完整类路径**写进 `outClassPath`（复活的支付步骤要用它）。
// 只读：不移动、不销毁任何东西。
bool HandHoldsItemMatching(const PlayerRef& player, const std::string& hint, std::string* outClassPath);

// 从主人手里拿走 `count` 个单位的 `classHint` 那种物品**并销毁**。
//
// 返回 true 的含义要读清楚：那件东西**已经离开他的手**，销毁要么当场确认了、要么已经排进
// 重试队列（`TickPlayerItems` 继续跟，超过期限会在日志里报 ERROR）。返回 false = 一个物品
// 都没有被移动，`failure` 里是给玩家看的原因。
bool ConsumeHeldItem(const PlayerRef& player, const std::string& classHint, int count,
                     std::string* failure);

// 每 tick 一次（游戏线程）：把没销毁成功的重试一遍，超期如实报 ERROR。
void TickPlayerItems();

}  // namespace pet::game
