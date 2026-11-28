cmake_minimum_required(VERSION 3.20)
project(ScumPetMod LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(PET_MOD_VERSION "1.0.0" CACHE STRING "Mod version string")
set(PET_OUTPUT_DIR "${CMAKE_SOURCE_DIR}/build/out" CACHE PATH "Deploy-ready output dir")
set(PET_PACKAGE_DIR "${CMAKE_SOURCE_DIR}/build/Release" CACHE PATH "Shippable package dir")

# Release hardening. The DLL is handed to third parties, so the Release build
# carries no RTTI (nothing in the tree uses dynamic_cast/typeid), no debug
# information and no .map -- the map stays a local debugging aid only.
option(PET_HARDEN_RELEASE "Strip RTTI/debug metadata from Release builds" ON)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "SCUMServer.exe is x64 only. Configure with -A x64.")
endif()

# ---------------------------------------------------------------------------
# Global compile settings
# ---------------------------------------------------------------------------
add_library(pet_flags INTERFACE)
target_compile_definitions(pet_flags INTERFACE
    UNICODE _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    PET_MOD_VERSION="${PET_MOD_VERSION}"
)
target_compile_options(pet_flags INTERFACE
    /W4 /permissive- /EHsc /utf-8 /Zc:__cplusplus /MP
    /wd4100   # unreferenced formal parameter
    /wd4324   # structure was padded due to alignment
)

if(PET_HARDEN_RELEASE)
    target_compile_options(pet_flags INTERFACE
        $<$<CONFIG:Release>:/GR->   # no RTTI metadata in the shipped binary
    )
    # No .pdb for Release: the compile database is the only copy of the layout.
    set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT
        "$<$<NOT:$<CONFIG:Release>>:ProgramDatabase>")
endif()

# Static CRT: the game server must not need a VC++ redistributable installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# ---------------------------------------------------------------------------
# MinHook
# ---------------------------------------------------------------------------
set(MINHOOK_DIR "${CMAKE_SOURCE_DIR}/third_party/minhook")
if(EXISTS "${MINHOOK_DIR}/src/hook.c")
    add_library(minhook STATIC
        "${MINHOOK_DIR}/src/hook.c"
        "${MINHOOK_DIR}/src/buffer.c"
        "${MINHOOK_DIR}/src/trampoline.c"
        "${MINHOOK_DIR}/src/hde/hde64.c"
    )
    target_include_directories(minhook PUBLIC
        "${MINHOOK_DIR}/include"
        "${MINHOOK_DIR}/src"
        "${MINHOOK_DIR}/src/hde"
    )
    set_target_properties(minhook PROPERTIES C_STANDARD 11)
else()
    message(FATAL_ERROR
        "MinHook not found at ${MINHOOK_DIR}. Run:\n"
        "  git clone --depth 1 https://github.com/TsudaKageyu/minhook.git third_party/minhook")
endif()

# ---------------------------------------------------------------------------
# pet_core -- engine-agnostic infrastructure shared by every target
# ---------------------------------------------------------------------------
set(PET_CORE_SOURCES
    src/core/log.cpp
    src/core/config.cpp
    src/core/memory.cpp
    src/core/hook.cpp
    src/core/state_store.cpp
    src/ue4/offsets.cpp
    src/ue4/discovery.cpp
    src/ue4/ue_types.cpp
    src/ue4/fname_pool.cpp
    src/ue4/object_array.cpp
    src/ue4/reflection.cpp
    src/ue4/dump.cpp
    src/pet/pet_levels.cpp
    # 物品的两条纯规则：类路径 -> 短名，以及"掉落之后主人手里空了吗"那个真值表。
    # 2026-09-22 回滚时它们从 bag.cpp 里搬到这里 —— 复活取针那条路现在还在用第二条判据，
    # 而它必须继续被单测钉住（那几格是拿线上日志换来的）。
    src/game/item_rules.cpp
    # 战斗模式（自动/护卫/自由）：纯逻辑，不碰引擎，所以进 pet_core 而不是 DLL 目标。
    # 单元测试直接链它。
    src/pet/pet_mode.cpp
    # 通行证（BattlePass）：判定与累计是纯逻辑留在 pet_core —— 单测要直接链它。
    # "该发哪几行、加成叠加到多少、待领取算不算发过"这三件事才是会算错的地方，
    # 而它们一行引擎代码都不需要。**真的去生成物品**那一步走一层转交
    # （pet/battle_pass_grant.cpp，在 DLL 目标里）：pet_core 不能引用 DLL 目标里的符号，
    # 否则测试目标全部链接失败。
    src/pet/battle_pass.cpp
    # 复活（凤凰针）的判定那一半：日界、每日额度、以及"现在该救还是该取消"的状态机。
    # 和 pet_mode.cpp 同一个理由留在 pet_core —— 这三件事都会算错，而它们一行引擎代码
    # 都不需要。**真的去救**那一步在 DLL 目标里（pet/revive_exec.cpp）。
    src/pet/revive.cpp
    src/game/melee_play_rate.cpp
    # "哪一次挥砍该成为宠物的攻击动画"：同样是纯逻辑，同样进 pet_core 让单测直接钉住它。
    # 这条规则正是把宠物变成"握着刀却打空手"的那一次，所以它必须有回归测试。
    src/game/melee_template.cpp
)

add_library(pet_core STATIC ${PET_CORE_SOURCES})
target_include_directories(pet_core PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/third_party"     # json.hpp
)
target_link_libraries(pet_core PUBLIC pet_flags minhook)

# ---------------------------------------------------------------------------
# Target 1: SCUMPetMod.dll
# ---------------------------------------------------------------------------
add_library(SCUMPetMod SHARED
    src/dllmain.cpp
    src/game/actor.cpp
    src/game/player.cpp
    src/game/hooks.cpp
    src/pet/pet_manager.cpp
    src/pet/pet_ai.cpp
    # 主人手上/脚边的**真物品 actor** 的两个原语：生成一件（通行证发奖）、
    # 从手里拿走并销毁一件（复活取针）。碰引擎，所以进 DLL 目标。
    src/game/player_item.cpp
    # 通行证发物品那一步（SpawnBattlePassItem -> game::SpawnItemOnGround）。
    # 单独一个文件、进 DLL 目标：pet_core 不能引用 DLL 目标里的符号。
    # 单测目标用 tests/battle_pass_item_stub.cpp 提供替身。
    src/pet/battle_pass_grant.cpp
    # 复活那一步真正碰引擎的动作（读主人死没死、按候选名单试着把人拉起来、验证之后取针）。
    # 单独一个文件、进 DLL 目标，理由与 battle_pass_grant.cpp 相同：pet_core 不能引用
    # DLL 目标里的符号，否则测试目标会全部链接失败。
    src/pet/revive_exec.cpp
    src/commands/command_router.cpp
)
target_link_libraries(SCUMPetMod PRIVATE pet_core)
# The link map is a crash-RVA -> function aid for us, never shipped, so it goes
# to the build tree rather than to the clean deploy output.
target_link_options(SCUMPetMod PRIVATE
    "/MAP:${CMAKE_BINARY_DIR}/SCUMPetMod.map" "/MAPINFO:EXPORTS")
# Deliberately no /GL//LTCG: it changed the image size by less than 1% and the
# /OPT:ICF folding it implies could merge two of our functions that MinHook
# addresses individually. Not worth any risk to a live game server.
set_target_properties(SCUMPetMod PROPERTIES
    OUTPUT_NAME "SCUMPetMod"
    PREFIX ""
    SUFFIX ".dll"
)

# ---------------------------------------------------------------------------
# Target 2: version.dll proxy loader
#
# SCUMServer.exe loads version.dll from its own directory during startup and
# Windows searches the application directory before System32, so this proxy
# wins, forwards every real export, then loads SCUMPetMod.dll.
# ---------------------------------------------------------------------------
if(EXISTS "${CMAKE_SOURCE_DIR}/loader/version_proxy.cpp")
    add_library(version_proxy SHARED loader/version_proxy.cpp)
    target_link_libraries(version_proxy PRIVATE pet_flags)
    set_target_properties(version_proxy PROPERTIES
        OUTPUT_NAME "version"
        PREFIX ""
        SUFFIX ".dll"
    )
    if(EXISTS "${CMAKE_SOURCE_DIR}/loader/version.def")
        target_sources(version_proxy PRIVATE "${CMAKE_SOURCE_DIR}/loader/version.def")
    endif()
else()
    message(WARNING "loader/version_proxy.cpp is missing; only SCUMPetMod.dll will be built")
endif()

# ---------------------------------------------------------------------------
# Tests
#
# The mod cannot be exercised without a running SCUM server, but the riskiest
# logic -- FName pool layout, handle math and the structural validators -- is
# covered by a synthetic-pool test that runs as a plain console program.
# ---------------------------------------------------------------------------
enable_testing()

# 每个测试目标都链接 pet_core，而 pet_core 里有一个符号是**故意**留给链接期替换的
# （它要调 DLL 目标里的东西）：battle_pass::SpawnBattlePassItem。
# tests/stubs/*.cpp 提供一份什么也不做的替身。
# 单独编译成目标文件、再链进每个测试目标 —— 直接把 .cpp 加进测试的可执行文件里，
# 在多个目标之间会重复定义同一个符号（前两个测试当初就是这么踩到的）。
#
# 复活（revive）那一路**不需要**替身：revive_exec.h 里那些引擎函数只有 DLL 目标实现，
# 而 pet_core 的 revive.cpp 一个都不调用（它全是纯逻辑），所以测试目标里根本没有对它们的
# 引用，链接器不会抱怨。
#
# 2026-09-22 回滚：原来还有一份 `affection_visual_stub.cpp`（喂食表现层的替身）。
# 喂食整套删掉之后那个符号也不存在了，替身随之删除。
add_library(pet_test_stubs STATIC
    tests/stubs/battle_pass_item_stub.cpp
)
target_link_libraries(pet_test_stubs PRIVATE pet_flags)
target_include_directories(pet_test_stubs PUBLIC "${CMAKE_SOURCE_DIR}/src")
# 替身用 #ifdef 包着，宏在这里定义（原来的做法是在测试目标上定义，现在替身单独成一个库，
# 宏就必须跟着它走 —— 只定义在测试目标上等于替身里一行都没有）。
target_compile_definitions(pet_test_stubs PUBLIC
    PET_BATTLE_PASS_ITEM_STUB
)

add_executable(PetModTests tests/test_discovery.cpp)
target_link_libraries(PetModTests PRIVATE pet_core pet_test_stubs)
set_target_properties(PetModTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY         "${PET_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG   "${PET_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PET_OUTPUT_DIR}"
)
add_test(NAME discovery COMMAND PetModTests)

# 战斗模式（自动/护卫/自由）。这次改动里不需要引擎就能证明的那一半全在这里：
# 中英文写法的解析、模式 x Global 的取值换算与夹取、以及"该不该脱战、该不该收回"
# 的判定表边界。宠物跑起来之后只能靠日志判断，先把这三件事钉死。
add_executable(PetModModeTests tests/test_modes.cpp)
target_link_libraries(PetModModeTests PRIVATE pet_core pet_test_stubs)
set_target_properties(PetModModeTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY         "${PET_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG   "${PET_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PET_OUTPUT_DIR}"
)
add_test(NAME modes COMMAND PetModModeTests)

# 通行证（BattlePass）。这套功能里会算错的部分都不需要引擎："该等级及更高等级"的累计、
# RequireClaim 的排队差集（重复排队 = 重复发放，漏排队 = 奖励消失），以及——最要紧的
# 一条——Config::Load 结尾那次 Save() 会不会把这个段抹掉。最后这条只能靠真的写文件、
# 真的读回来证明，靠读代码是证不出来的。
add_executable(PetModBattlePassTests tests/test_battle_pass.cpp)
target_link_libraries(PetModBattlePassTests PRIVATE pet_core pet_test_stubs)
set_target_properties(PetModBattlePassTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY         "${PET_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG   "${PET_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PET_OUTPUT_DIR}"
)
add_test(NAME battlepass COMMAND PetModBattlePassTests)

# 复活（凤凰针）的判定。风险集中在"不该扣的时候扣了"和"该扣的时候没扣"：
# 状态判据（死/昏/活/未知四态怎么分）、"救活了没有"的判据（Unknown 不算活 ——
# 那正是"吃掉一个针却没救人"的形状）、每日额度的日界与剩余次数、以及延迟期间情况变了
# 该走哪条取消分支（取消了就一个针都不扣）。这些全是纯逻辑，一行引擎代码都不需要 ——
# 而它们正是真机上出问题时最可能算错的地方。
add_executable(PetModReviveTests tests/test_revive.cpp)
target_link_libraries(PetModReviveTests PRIVATE pet_core pet_test_stubs)
set_target_properties(PetModReviveTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY         "${PET_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG   "${PET_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PET_OUTPUT_DIR}"
)
add_test(NAME revive COMMAND PetModReviveTests)

# ---------------------------------------------------------------------------
# Output layout
# ---------------------------------------------------------------------------
set(PET_TARGETS SCUMPetMod)
if(TARGET version_proxy)
    list(APPEND PET_TARGETS version_proxy)
endif()

foreach(tgt ${PET_TARGETS})
    set_target_properties(${tgt} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY         "${PET_OUTPUT_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG   "${PET_OUTPUT_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PET_OUTPUT_DIR}"
        LIBRARY_OUTPUT_DIRECTORY         "${PET_OUTPUT_DIR}"
        LIBRARY_OUTPUT_DIRECTORY_DEBUG   "${PET_OUTPUT_DIR}"
        LIBRARY_OUTPUT_DIRECTORY_RELEASE "${PET_OUTPUT_DIR}"
    )
endforeach()

message(STATUS "ScumPetMod ${PET_MOD_VERSION} -> ${PET_OUTPUT_DIR}")

# ---------------------------------------------------------------------------
# package -- the folder that actually gets handed to a customer.
#
# Nothing that helps reverse-engineering or debugging travels with it: no .map,
# no .lib/.exp, no test binary, no unused backup DLLs. Only the two DLLs, the
# example config and the manuals.
#
# The staging itself is a PowerShell script rather than a chain of -E copy
# calls: the manual file names are Chinese, and CMake's copy arguments are
# destroyed by the ANSI code page round-trip through MSBuild on Windows.
# ---------------------------------------------------------------------------
add_custom_target(package
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_SOURCE_DIR}/tools/package.ps1"
            -Src "${CMAKE_SOURCE_DIR}"
            -Out "${PET_PACKAGE_DIR}"
            -ModDll "$<TARGET_FILE:SCUMPetMod>"
            -ProxyDll "$<TARGET_FILE:version_proxy>"
    DEPENDS SCUMPetMod version_proxy
    COMMENT "Staging the customer package in ${PET_PACKAGE_DIR}"
    VERBATIM
)
