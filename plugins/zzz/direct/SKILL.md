---
name: zzz-assistant
description: 绝区零一条龙本机后端连接，查询应用、操作和当前运行状态。
tags: 绝区零, ZZZ, 一条龙
requiresProviders: zzz
alwaysLoad: true
---
# 绝区零一条龙

通过一条龙官方本机后端查询。`plugin.zzz.status` 检查服务就绪状态和最近运行状态。`plugin.zzz.catalog.search` 返回当前实例中的应用，用 `plugin.zzz.catalog.describe` 查看指定应用。用 `plugin.zzz.operations.search` 查询操作目录。这些接口只提供查询。服务连接、应用启用与游戏状态分别判断。
