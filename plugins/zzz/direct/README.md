# 绝区零一条龙本机服务直连

Pudding 用标准输入输出启动此 MCP 提供者，无需命令行参数。请先在一条龙的开发工具中开启本机后端服务。提供者只读取 `127.0.0.1:23001`，禁用代理和重定向，不会启动游戏、提交操作或改写配置。

每次查询都先检查 `/health` 的服务名 `zzz_od`、成功标记和就绪标记，再从 `/game/status` 获取运行状态。服务离线、身份不符、字段异常或超时都返回未连接。未读到版本号时省略版本字段。

| MCP 工具 | 参数与作用 |
| --- | --- |
| `connection.status`、`connection.connect`、`status` | 无参数，重新检查服务，返回 `mode`、`connected`、`ready` 和运行状态或失败原因 |
| `catalog.search` | 从 `/game/applications` 查询应用，可传 `query`、`offset`、`limit`，默认包含所有已登记的应用，传 `includeInternal: false` 限定已启用或可独立运行的应用 |
| `catalog.describe` | 传入 `appId`，读取对应应用的名称与启用状态 |
| `operations.search` | 从 `/game/operations` 查询操作 ID 和类名，可传 `query`、`offset`、`limit` |

分页默认从 0 开始，每次 20 项，上限 50 项。有更多结果时将 `nextOffset` 用作下次的 `offset`。

在桥仓根目录编译，输出为 `target/direct/release/pudding-zzz-direct.exe`。

```powershell
$env:TEMP = $env:TMP = $env:TMPDIR = [IO.Directory]::CreateDirectory((Join-Path $PWD 'target/tmp')).FullName
cargo build --release --locked --offline --manifest-path plugins/zzz/direct/Cargo.toml --target-dir target/direct
```
