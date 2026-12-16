# Frontline

Frontline 是一个用 Unreal Engine 5.8 开发的架空世界观、单人连级即时战略（RTS）原型。核心玩法用 C++ 实现，蓝图用于表现和关卡配置。

## 原型已实现

- 小队点选与框选、队形切换、数字编组、移动和指令队列。
- 方向掩体、压制、士气和撤退恢复。
- 敌方 AI 可自主巡查、寻找掩体、撤退并在恢复后重新参战。
- 小队移动先检测能否直走；遇到阻挡时使用自实现的 40 cm 网格 A*。局部避让与窄口放行单独处理。

## 源码入口

- [寻路与队形规划](Frontline/Source/Frontline/Movement/RTSFormationPlanner.cpp)
- [小队移动与指令执行](Frontline/Source/Frontline/Squads/RTSSquadMovementSubsystem.cpp)
- [战斗模拟与敌方 AI](Frontline/Source/Frontline/Combat/RTSCombatSimulation.cpp)
- [UE 工程描述](Frontline/Frontline.uproject) · [工程配置](Frontline/Config)

## 公开范围

本仓库是开发中的**源码快照**，包含 C++ 源码、UE 配置和 .uproject。不包含地图、素材、第三方插件、日志或可执行文件；克隆后不能直接运行完整原型。
