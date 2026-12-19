<div align="center">

<img src="https://raw.githubusercontent.com/Pudding-Player/Pudding/main/assets/brand/avatar.png" width="72" alt="Pudding" />

# Pudding ZZZ Bridge

[Pudding](https://github.com/Pudding-Player/Pudding) 接入 ZZZ一条龙（绝区零）的原生桥与插件。

[![License: GPL v3](https://img.shields.io/badge/License-GPL%20v3-blue.svg)](LICENSE) ![Platform](https://img.shields.io/badge/Platform-Windows-0078D6.svg) ![Language](https://img.shields.io/badge/C%2B%2B-blue.svg)

[Pudding 主仓](https://github.com/Pudding-Player/Pudding) · [ZZZ一条龙](https://github.com/OneDragon-Anything/ZenlessZoneZero-OneDragon) · [插件说明](plugins/zzz/README.md)

</div>

> 本仓库是 Pudding 的适配桥，不是 ZZZ一条龙本体；ZZZ一条龙由其原项目维护。

## 能力

- **C++ 原生反射桥**：注入器与桥 DLL 经本地管道通信，通过模块反射调用 ZZZ一条龙的现成功能，任务在宿主主线程派发执行。
- **插件**（`plugins/zzz/`）：工具清单与领域技能，Pudding 据此发现已注册应用，读取实例、应用组与运行记录，修改已加载的配置，提交独立应用或一条龙组合并控制运行状态。
- **软件源码**：在「工具与扩展 → 插件 → 软件源码」选择「下载源码」，可供助手按需查阅。插件只附带版本和校验信息。

## 接入

本仓独立包含桥源码、插件清单、技能和生成协议，不依赖主仓源码即可编译。主仓通过锁定提交获取并组装，插件可独立交付；一条龙可先手动打开，也可在连接设置中允许插件启动 GUI。连接不会运行游戏任务。

## 构建

Windows 安装 Visual Studio 2022 C++ Build Tools 后：

```cmd
plugins\zzz\bridge\build.cmd --production
```

产物位于 `target/bridge/zzz/`。生成文件已纳入版本控制；契约或公共协议变化时由主仓的 `scripts/generate-adapter-disclosure.mjs` 同步，并将结果提交本仓。

桥协议、注入链路与使用边界的完整说明见[插件说明](plugins/zzz/README.md)。

## 许可

本仓库以 [GPL v3](LICENSE) 发布，Copyright © 2026 Pudding contributors。ZZZ一条龙与第三方依赖分别遵循其原许可与资源使用条件。
