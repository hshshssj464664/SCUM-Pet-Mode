// 物品相关的纯规则。见 item_rules.h 顶部为什么这些判据必须单独活下来。
#include "game/item_rules.h"

namespace pet::game {

std::string LabelOfPath(const std::string& objectPath) {
    if (objectPath.empty()) return "<空>";
    const size_t dot = objectPath.rfind('.');
    return dot == std::string::npos ? objectPath : objectPath.substr(dot + 1);
}

bool HandIsEmptyAfterDrop(bool dropInvoked, bool ufnReportsItem, bool fieldReadable,
                         bool fieldReportsItem) {
    // 一、我们**没有**调用任何入口：东西一定还在他手里。这一格挡的是"凭空记账"。
    if (!dropInvoked) return false;

    // 二、**字段说手空了** —— 这是本次修复的核心。
    //
    // `GetItemInHands` 在东西刚被拿走的那一瞬间仍然报告"还拿着"（引擎还没结算），所以
    // "UFunction 说还拿着 + 字段说空了"必须算成功。以前这一格被判成失败，于是整袋回退、
    // 主人看到的是"东西还在你手上"。
    if (fieldReadable && !fieldReportsItem) return true;

    // 三、UFunction 说手空了（传统成功路径）。字段读不到也算成功 —— 这一侧是引擎自己说的。
    if (!ufnReportsItem) return true;

    // 四、字段读不到，而 UFunction 说还拿着 —— **维持失败**。
    // "不知道"不等于"知道"，把读不到当成手空会凭空记一件东西进账。
    return false;
}

}  // namespace pet::game
