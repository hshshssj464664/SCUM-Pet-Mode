// 物品相关的**纯规则**：不碰引擎、不碰全局状态，所以 tests 可以直接链接并断言它们。
//
// 为什么单独一个文件（2026-09-22 回滚时建的）：这个项目里"从主人手里拿走一件东西"只有一条
// 被实测验证过的判据链，而它现在同时被两个地方用 —— 复活付针（pet_manager 的 TickRescue）。
// 回滚把"口袋/上交/取回"整个模块删掉了，但**判据本身不能跟着消失**：那些判据是拿线上日志
// 换来的（尤其是下面前两条），删了就等于把踩过的坑重新挖一遍。
//
// 引擎那一半（调用掉落入口、认 actor、销毁、走外部接口）在 src/game/player_item.cpp，
// 它属于 DLL 目标；本文件属于 pet_core（引擎无关）。
#pragma once

#include <string>

namespace pet::game {

// 完整对象路径 -> 短名（面板/日志里给人看的那个名字）。
// 完整路径是 "/Game/.../BP_X.BP_X_C"，短名是最后一个点后面的部分。没有点就整串返回 ——
// 早期版本可能只存过短名，那种输入仍然要能显示出来。
std::string LabelOfPath(const std::string& objectPath);

// "掉落调用之后，主人手里到底空了吗" —— 这个判据只在这里定义一次。
//
// 真值表的每一格都是实测换来的，尤其是第三条：
//
//   * `dropInvoked = false` → **永远不算手空**，哪怕两个来源都说手空了。这一格挡的是
//     "没动手却记了一笔"，也就是复制；
//   * 两个来源分别是 `ConZCharacter::GetItemInHands`（UFunction）与 pawn 自己的
//     `_itemInHands` 属性。**它们会不一致，而且不一致是常态**：UFunction 在东西刚被拿走的
//     那一瞬间仍然报告"还拿着"，`_itemInHands` 字段才是那次移动的权威（这条实测写在
//     pet.h 的 RemoveItemInHands 注释里）；
//   * `fieldReadable = false`（偏移算不出来）**不等于**手空：不知道不能当成知道，
//     否则会凭空记一件东西进账。
[[nodiscard]] bool HandIsEmptyAfterDrop(bool dropInvoked, bool ufnReportsItem, bool fieldReadable,
                                        bool fieldReportsItem);

}  // namespace pet::game
