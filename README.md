# Frontline

Frontline 是一个用 Unreal Engine 5.8 开发的架空世界观、单人连级即时战略（RTS）原型。核心玩法用 C++ 实现，蓝图用于表现和关卡配置。

## 当前开发进度（2026-12-25 源码快照）

- 核心操作：小队点选与框选、队形切换、数字编组、移动、指令队列和 HUD 已有原型。
- 寻路：`Test_Combat` 默认采用混合寻路；可用时使用 UE Recast/NavMesh 路径，失败时回退至直线或 40 cm 网格 A*。开阔地局部避让、窄口放行和最终队形归位分开处理。
- 玩法系统：占点与首关目标、迷雾、小地图、建筑驻扎、资源、增援、补员均已有原型及部分编辑器内验证，尚未完成正式验收。
- P8 独立车辆原型与 P9 AI 协同已有局部验证；多单位大规模、长期稳定性等仍需测试。
- 美术：角色 V5 已有预览，下一阶段计划采用 MPFB/MetaHuman 与 Blender 的专业人体及角色美术流程；V6 尚未确认交付。

## 任务状态

| 里程碑 | 当前状态 |
| --- | --- |
| P6 建筑驻扎与占领 | TESTING |
| P7 资源、增援与补员 | TESTING |
| P8 独立车辆测试场 | TESTING |
| P9 AI 协同原型 | TESTING |
| V6 专业角色美术流程 | 计划 / 待验证 |
| 完整垂直切片、Windows 独立发行包 | 待验收 |

开发环境已迁移至 UE 5.8.4；独立兼容副本编译、基线地图加载通过，但不等同于正式工程的完整游戏验收或独立打包。

## 源码入口

- [寻路与队形规划](Frontline/Source/Frontline/Movement/RTSFormationPlanner.cpp)
- [小队移动与指令执行](Frontline/Source/Frontline/Squads/RTSSquadMovementSubsystem.cpp)
- [战斗模拟](Frontline/Source/Frontline/Combat/RTSCombatSimulation.cpp)
- [资源与增援](Frontline/Source/Frontline/Combat/RTSSupply.inl)
- [车辆原型](Frontline/Source/Frontline/Vehicles/RTSVehicleLab.cpp)
- [UE 工程描述](Frontline/Frontline.uproject) · [工程配置](Frontline/Config)

## 公开范围

本仓库是开发中的 **源码快照**，包含 C++ 源码、UE 配置和 .uproject。不包含地图、素材、第三方插件、日志或可执行文件；克隆后不能直接运行完整原型。开发中的素材与测试记录保留在本地工程中。
