# SWAT 4 平滑插值客户端插件（`Swat4Smooth`）

[English](README.md) | [简体中文](README.zh-CN.md)

> 由 **SWAT4 中文社区** 制作并发布 — 官方网站：https://swat4.cn

本插件为 **纯客户端视觉层网络纠偏平滑插件**（`ddraw.dll` + `Swat4Smooth.ini`，类似 CS2 `cl_smooth` / UE4 `NetworkSmoothLocation`），用于彻底消除 SWAT 4 联机游玩时因服务端位置纠偏（`ClientAdjustPosition` / `ClientUpdatePosition`）及延迟抖动引起的第一人称画面瞬移、卡顿拉回、楼梯/连续蹲起镜头跳变等问题。

插件 **不修改任何游戏地图、脚本（`.u`）或材质（`.utx`）文件**，服务端零改动，**100% 通用全网所有服务器**（零 MD5 校验报错、零版本冲突踢出）。

## 支持操作系统
- **Windows 10 / Windows 11**（32 位 / 64 位 / ARM64）：**开箱即用**，无需任何额外运行库。
- **Windows 7 SP1 / Windows 8 / Windows 8.1**（32 位 / 64 位）：**完整兼容**（零 Win8+ 系统内核 API 依赖）。
  - *注：若在极简/未打补丁的旧版 Windows 7 SP1 上提示缺少 `api-ms-win-crt-*.dll`，安装微软官方 **Visual C++ 2015–2022 Redistributable (x86)** 或系统更新 `KB2999226` 即可（大多数日常 Win7 电脑已自带）。*
- **不支持 Windows XP / Vista**。

## 支持的游戏版本与模组
- SWAT 4 原版（1.0 / 1.1）
- SWAT 4：斯氏集团（TSS / `Swat4X.exe`）
- SEF 及其衍生模组、SSF、SAS 等各类模组
- **与社区其他插件完全兼容（任意加载顺序链式共存）**：本插件为 `ddraw.dll`，支持原子链式 `0xE9` 跳转接管，可与多语言聊天插件（`dinput8.dll`）、2D 回放录制插件（`msimg32.dll`）及地图扫描插件（`winmm.dll`）同时使用零冲突。
- **与画质/渲染补丁完全兼容**：可与 ReShade / DXVK / dgVoodoo2 等第三方 `d3d9.dll` 补丁直接共存，无需改名或链式配置。

## 核心特性
- **原生网络延迟自适应（`100 ~ 200 ms`）**：通过 UE2 反射实时读取原生 `PlayerController.ExactPing`，以 1.5 秒慢速滑动平均按公式 `clamp(55 + 0.45 × PingMs, AutoMinMs, AutoMaxMs)` 自动调节水平平滑时间——低延迟玩家柔和顺手，跨洲高延迟玩家缓冲充足：
  | 实时网络延迟（ExactPing） | 自动匹配水平平滑时间 | 95% 收敛耗时 |
  | :---: | :---: | :---: |
  | `≤ 100 ms`（本地 / 低延迟） | **`100 ms`**（下限） | ~0.20 秒 |
  | `140 ms` | **`118 ms`** | ~0.23 秒 |
  | `180 ms` | **`136 ms`** | ~0.27 秒 |
  | `240 ms` | **`163 ms`** | ~0.32 秒 |
  | `≥ 322 ms`（跨洲超高延迟） | **`200 ms`**（上限） | ~0.40 秒 |
- **仅联机客户端自动启用**：通过原生 `Pawn.Role == ROLE_AutonomousProxy` 识别联机客户端；**单机剧情、自建局域网房主（`ROLE_Authority`）以及专用服务端（`DedicatedServer.exe` / `UCC.exe`）均自动完全休眠**。
- **单级解析临界阻尼弹簧 + 高频往复振荡 `C¹` 抗震颤**：常规纠偏采用严格零过冲速度钳位（绝不反冲过零）；当检测到移动同时连续蹲起等引发的 10~30Hz 180° 正反高频纠偏时，自动平滑切入速度连续（`C¹`）低通湍流模式并叠加 `PlayerCalcView` 水平漏网跳变兜底，彻底消除高速视角震颤。
- **独立垂直轴保护（`100 ms` 锁频 + 连续连蹲柔和防震）**：垂直 Z 轴独立锁定 `100 ms` 精确贴合引擎 `Pawn.UpdateEyeHeight` 曲线；单次快速蹲起保持原版零延迟且无二次下坠，连续高频蹲起时按需平滑降频至二阶低通滤震，完全不影响正常跳跃/高空下落手感。
- **第一人称手臂、武器（`Hands`）与 FRTE 镜内准星/画中画瞄具 100% 同步**：主视角相机、手持武器模型（含视觉惯性对齐，消除纠偏瞬间枪身惯性错位）、FRTE 独立 3D 镜内准星层（`FRTEADSReticle` / `SceneReticle`）以及画中画瞄具渲染视口（`ScopeScreen` / `PIPScreen`）同帧锁步同步，机瞄、红点/全息/倍镜移动及开火绝不出现准星乱飘或与枪身错位。
- **静态世界射线防穿墙切向滑移 + 单帧结果缓存**：使用仅检测静态地图几何体的射线掩码（`0x0084`）+ 墙面切向滑移，绝不误触门体碰撞体积且永不硬清零平滑缓冲；同一帧内引擎多次调用 `PlayerCalcView` 时自动复用首帧结果，彻底消除冗余射线检测开销。
- **切屏保护与局内热键控制**：`Alt+Tab` 切屏或严重卡死（单帧 `> 250 ms`）自动安全清空残余偏移；局内支持 **`F9` 一键开关**、**`F10` 热重载配置**，并在左下角原版聊天栏输出彩色状态提示；默认 `DebugLog=0` 彻底零写盘。

## 安装方法（关键：必须放到 `Swat4.exe` / `Swat4X.exe` 所在目录！）

将本目录下的 **`ddraw.dll`** 和 **`Swat4Smooth.ini`** 两个文件复制到游戏主程序目录即可：

1. **玩资料片 TSS / SEF 及其衍生模组 / SSF / SAS 等模组（最常用）**：
   放到 **`SWAT4\ContentExpansion\System\`**（即 `Swat4X.exe` 所在目录！**注意**：SEF / FR / FRTE 等模组的启动脚本都是调用 `ContentExpansion\System\Swat4X.exe`，所以不要放到 `SEF\System\` 目录）。
2. **玩 SWAT4 原版 1.0 / 1.1**：
   放到 **`SWAT4\Content\System\`**（即 `Swat4.exe` 所在目录）。

安装完成后直接正常启动游戏连入联机服务器即可自动生效。

## 卸载方法
直接删除对应 `System` 目录下的 `ddraw.dll` 和 `Swat4Smooth.ini`（以及如开启过日志产生的 `Swat4Smooth.log`）即可 100% 还原原版。

## 局内热键与使用说明
- **`F9`（实时开关对比）**：进入联机服务器后可随时按 `F9` 切换开/关，左下角聊天栏会直接弹出彩色状态提示（通过原生 `HUDPage.ChatPanel.AddChat` 输出，联机 100% 可见）：
  - `[Swat4Smooth] ON (Auto 118ms | Ping 140ms)`
  - `[Swat4Smooth] OFF`
- **`F10`（配置热重载）**：局内切出修改 `Swat4Smooth.ini` 并保存后，切回游戏按 **`F10`** 即可立即热重载生效，无需重启游戏。

## 配置说明（`Swat4Smooth.ini`）
- `Enabled=1`：默认开关（`1` 开启 / `0` 关闭）。
- `AutoSmooth=1`：是否启用基于实时延迟（`ExactPing`）的自适应平滑（`1` 开启 / `0` 改用固定 `SmoothTimeMs`）。
- `AutoMinMs=100`：自适应平滑下限（毫秒，允许范围 `20`～`200`，默认 `100`）。
- `AutoMaxMs=200`：自适应平滑上限（毫秒，允许范围 `AutoMinMs`～`250`，默认 `200`）。
- `SmoothTimeMs=100`：固定水平平滑时间常数（毫秒，仅 `AutoSmooth=0` 或刚进服未获取延迟时生效，范围 `10`～`300`）。
- `MaxSmoothDist=128`：最大平滑纠偏距离（虚幻单位，约 `2.5` 米）；超过此距离（如换局出生、传送、观战切换）直接瞬移不拖影。
- `MinSmoothDist=0.25`：忽略极微小噪声阈值（虚幻单位，约 `0.5` 厘米）。
- `AntiWallClip=1`：静态世界镜头防穿墙滑移开关（推荐保持 `1`）。
- `WallClipExtent=0.0`：防穿墙射线包围盒半径（默认 `0.0`，避免贴墙/过门时误触）。
- `SmoothVertical=1`：是否平滑垂直 Z 轴（上下楼梯 / 蹲起跳变，`1` 开启 / `0` 仅平滑水平）。
- `ToggleKey=F9`：局内实时开关热键（支持 `F1`～`F12` 或填 `0` 禁用）。
- `ReloadKey=F10`：局内实时重载配置热键（支持 `F1`～`F12` 或填 `0` 禁用）。
- `ShowToggleHint=1`：按热键时是否在左下角聊天栏显示彩色提示（`1` 显示 / `0` 静默）。
- `DebugLog=0`：默认 `0`（完全零写盘）；如需排查问题可改为 `1`，将在同目录生成 `Swat4Smooth.log`。
- `VerboseLog=0`：逐条记录每次纠偏详情（仅深度排障时配合 `DebugLog=1` 使用，平时保持 `0`）。

## 从源码自行编译
完整 C++ 源码已附带在 `src/` 目录中。安装 [Zig](https://ziglang.org/) 后在插件根目录执行：
```powershell
.\src\build.ps1
```

## 预编译版本下载
前往 [GitHub Releases](https://github.com/Jaylin-P/SWAT-4-Smooth-Interpolation-Plugin/releases) 直接下载编译好的 `ddraw.dll` 与配置包。

## 问题反馈
如在使用过程中遇到任何问题，请发送邮件反馈至 [support@swat4.cn](mailto:support@swat4.cn)（如有辅佐说明的附件，例如截图、录屏、`Swat4Smooth.log` 日志等，请一并带上）。

## 开源协议
本项目基于 [MIT License](LICENSE) 开源。
