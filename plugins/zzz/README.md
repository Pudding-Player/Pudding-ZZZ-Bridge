# 绝区零一条龙本体插件

插件在已运行的一条龙 GUI 或后台进程内动态挂接本体运行时，不依赖该软件是否提供 MCP。启用插件后点击连接，优先使用已有 GUI 或后台。开启「软件未运行时启动」后，插件按安装目录选择官方启动器或现有虚拟环境的 GUI 入口，不运行一条龙任务。非标准安装目录可写入插件数据目录的 host-directory.txt。开启后台启动时，有官方后台模块及运行环境的安装使用本机后台服务，仅监听 127.0.0.1。完整发行包使用自带启动器，插件仅在启动期间收起该进程新建的窗口；不会点击资源下载或改变已有窗口。用户可从任务栏恢复发行版界面。

## 软件源码与应用目录

`api.search` 默认按当前宿主发现，`group=operations` 直接使用一条龙后台的运行时反射目录。插件检查后台与当前桥是否同一进程，使用宿主声明中的模块、类型和参数构造接口。连接仅有 GUI 的进程时，应用和对象目录仍可读取，后台操作单独报告不可用。

例如地图传送需要区域名与传送点名。先从本次搜索结果取 `methodId`，再用 `api.describe` 核对用途、节点说明、参数与当前实例。提交使用原参数名，不能自行传入上下文或构造代码。运行结果按 `operation.status` 的启动时间核对。反射允许发现新版本的操作类，不能传为 JSON 的必填对象仍需宿主提供构造契约。

插件清单绑定[绝区零一条龙 v2.6.2](https://github.com/OneDragon-Anything/ZenlessZoneZero-OneDragon/releases/tag/v2.6.2) 的正式提交，来自 main 分支。需要助手查阅实现时，在「工具与扩展 → 插件 → 软件源码」选择「下载源码」。来源和校验信息随插件交付，源码由用户单独下载。助手通过 Pudding 的只读源码工具按路径、关键词或行号定位实现。下载前仍可使用已连接的应用目录。

- 应用详情返回本机工厂模块、内置应用的源码相对路径、按实例缓存的记录和配置分组。可用性以当前运行的软件为准。
- 一条龙组合提供独立的整组入口。应用组的顺序、启用状态和实例范围可以单独查看。调整顺序或开关会回读核对，不启动任务。
- 任务控制提供运行、暂停、继续和停止。普通应用沿用当前实例，整组执行沿用宿主选定的实例范围。仅供发现的成员标记为不可直接调用。
- `api.search` 默认合并业务和本体目录。按 `tasks`、`settings`、`runtime` 分组可分别查看启动入口、配置与本体。启动入口 `task.<应用 ID>.start` 按现场登记区分单项与整组。配置入口 `app.<应用 ID>.config.get/set` 复用已加载实例的配置读写契约。选择目标后用 `api.describe` 读取参数，使用条目自己的目录版本。
- 配置及控制对象从当前上下文和本体目录发现，支持现存实例、方法、字段与组合结构。插件不为具体玩法指定必须配置的字段。

- 独立应用配置按宿主工厂的真实 `create_config` 实现登记。先调用 `app.<ID>.config.load` 显式加载并回读指定实例、分组的配置，再读取或按 `configHash` 修改；加载可能创建默认配置文件，不启动游戏或任务。只读查询不隐式加载。没有独立配置的应用标明共享设置范围，可从 `runtime` 查询宿主配置对象，避免把抽象工厂的占位方法当成可用配置。

- 查询某实例的应用记录用 `records.list`。预览整组执行用 `group.preview`，按 `hasMore` 翻页，保留实例轮换和组内顺序。`unloadedInstances` 中的实例需要先在宿主加载。`recordLoaded=false` 只说明缓存缺失，历史成功不代表今天已完成。

## 组成

| 文件 | 作用 |
| --- | --- |
| `bridge/zzz_pure.hpp/.cpp` | 纯逻辑单元：键/值安全规则、规范 hash、HTTP 解析、job 状态机；测试目标只链接它。 |
| `bridge/zzz_core.cpp` | 生产核心：CPython C API 运行时解析（GetProcAddress）、白名单反射、业务与披露工具路由、WinSock 服务。 |
| `bridge/control_ipc.hpp` | 注入器与 DLL 之间的本地命名管道控制面协议（start/stop + 真实结果回执）。 |
| `bridge/zzz_dll.cpp` | DLL 入口：DllMain 只拉起控制面 worker；不导出任何远程线程可调用的入口。 |
| `bridge/injector.cpp` | 注入器：全文件只有一次指向系统 LoadLibraryW 的远程线程；经控制面下发启动。 |
| `bridge/tests.cpp` | 纯逻辑测试：伪 pending 回调队列驱动 job 状态机，不含任何宿主接口。 |
| `bridge/build.cmd` | MSVC C++20（静态 CRT /MT）构建入口，输出 `target/bridge/zzz/`。 |

## 主线程派发（Qt 队列 poster）

目录 hash 同时绑定本次附着会话的随机标识；停止、重连后，旧连接与旧目录凭据不能继续提交。停止会取消未开始的回调，已执行中的操作保持未知语义，不会因断开连接而被冒充为未执行。解释器函数表及必要上下文引用保持到宿主进程退出，避免重连与迟到回调互相释放对象。

`Py_AddPendingCall` 只在 Python 字节码边界执行；Qt GUI 长期停留在 C++ 事件循环
时，pending call 可能一直等到用户活动或下一个 Python 定时回调，BGI 式空闲窗口
无法保证响应。生产 poster 因此改用宿主已加载的
`PySide6.QtCore.QTimer.singleShot(0, context, functor)` 重载（官方文档明确
支持 msec/context/functor 形态，带 context 时可在任意线程安全调用，functor 在
context 所属 GUI 线程、持有 GIL 时执行）：

- context 取自 `PySide6.QtWidgets.QApplication.instance()`——只读取现存实例，
  绝不创建 App；`instance()` 为 None（无 GUI）即拒绝启动。
- 回调是纯 C++ 的 `PyCFunction`：静态 `PyMethodDef`（METH_NOARGS，DLL pin 生命
  周期）+ `PyCFunction_NewEx`，状态经 `PyCapsule` 携带；全程只用 CPython C API
  反射已加载对象，不 import 业务模块、不执行任何 Python 源码字符串、不链接
  Qt SDK。
- 生命周期：`consumed` 原子标志保证执行与丢弃二选一恰一次；Qt context 销毁
  丢弃回调时，capsule 析构经 discard 钩子取消并释放 ticket（等待方持有的
  `shared_ptr` 保证此间 job 与事件句柄存活），无 UAF、无二次释放。
- GIL 只在创建与投递期间持有，等待回调期间已释放；拿到 GIL 前已超请求期限的
  写操作不再晚投递，明确失败。
- 投递失败（无 PySide6 上下文、期限超限、Qt 拒绝）一律明确报错，不降级到会
  饥饿的 pending 路线；`PyCFunction_NewEx` / `PyCapsule_*` 等导出缺失时启动
  即拒绝（fail closed）。

## 注入方式（与 BGI 一致的单次 LoadLibraryW）

对刚映射进宿主的注入 DLL 再开第二个指向其导出函数的远程线程，在启用 CFG 的
宿主会以 0xC0000409/0xA 终止宿主（见 `bgi-bridge/native/injector.cpp` 顶部记载）。
本桥因此不导出任何函数，注入链路为：

1. 注入器做**唯一一次** `CreateRemoteThread`，目标只是系统 `LoadLibraryW`，
   把 `zzz_bridge.dll` 映射进目标进程；等待该线程退出确认映射后才释放远程
   路径内存，超时则保留分配直到宿主退出并如实报告结果未知。
2. DLL 的 DllMain 只禁用线程通知并拉起控制面 worker（新线程要等加载器锁
   释放后才开始运行，worker 全程 try/catch）。
3. worker 在锁外 pin 本模块，创建命名管道
   `\\.\pipe\Pudding.ZzzBridge.<宿主PID>`：`PIPE_REJECT_REMOTE_CLIENTS` +
   仅当前用户 DACL；不写宿主文件、不落令牌文件、不启动系统服务。
4. 注入器连接该管道，**先 `GetNamedPipeServerProcessId` 核对服务器进程就是
   显式指定的目标 PID，之后才发送令牌**，再下发启动配置；DLL 回执
   `StartBridgeCore` 的真实结果码。控制面常驻，支持 HTTP 停桥后再次启动。
5. 注入器最后通过 `/status` 验证桥已定位到唯一 `ZContext`。

## 构建

```
plugins\zzz\bridge\build.cmd          # 全量：zzz_bridge.dll、zzz_injector.exe、zzz_tests.exe
plugins\zzz\bridge\build.cmd --test   # 只构建纯测试 exe，不在本地运行（由隔离 runner 执行）
```

要求：MSVC 2022 x64（自动定位本机 `vcvars64.bat` 或 vswhere）、Windows SDK
（C++/WinRT `Windows.Data.Json`）、链接 `ws2_32.lib`、`bcrypt.lib`、
`windowsapp.lib`、`advapi32.lib`。全部产物使用静态 CRT（/MT），用户机器无需
安装 VC Runtime。中间 obj 与产物都在 `target/bridge/zzz/`；发布打包按此文件名
放入 `dist/plugins/zzz/bridge`（见 `scripts/package-adapters.ps1`）。

## 使用流程

在「工具与扩展 → 插件」打开绝区零一条龙，从右上角「更多」选择「检查更新」。发现新版后点击「查看新版」，也可直接访问[插件发布页](https://cnb.cool/pudding-player/Pudding/-/releases/tag/zzz-v0.7.0+1)。
停用插件后导入新版交付目录，按下面的连接步骤重新启用。交付目录的 `bridge-package.json` 记录包内文件的大小和 SHA-256，原生文件另附校验值。

随包说明见[连接与任务](skills/zzz-assistant/SKILL.md)及[操作手册](skills/zzz-operator/SKILL.md)。

1. 用户自己启动绝区零一条龙 GUI（源码或带 `src`+runtime 的发布包）。
2. 在宿主与 Pudding 两侧设置相同的令牌环境变量（默认名 `ZZZ_BRIDGE_TOKEN`，
   可见 ASCII，≥16 字符）。Pudding 侧的插件清单通过
   `X-Pudding-Token: ${ENV:ZZZ_BRIDGE_TOKEN}` 读取它。
3. 以与宿主相同的权限运行注入器：

   ```
   zzz_injector.exe --pid <一条龙GUI进程PID> [--token-env ZZZ_BRIDGE_TOKEN] [--port 23101]
   ```

   在交付目录中运行 `./start-bridge.ps1 -TargetProcessId <PID>`。开发目录的脚本入口为
   `./start-service.ps1 -TargetPid <PID>`。连接前校验双方 x64、宿主已
   加载 `python3xx.dll`；同路径 DLL 已加载时跳过重复注入直接走控制面；注入后
   通过 `/status` 验证桥已定位到唯一 `ZContext` 才算成功。
4. 桥启动后启用或重载 Pudding 插件，`plugin.zzz.status` 可用即连接成功。

## 支持形态与限制

- 支持：源码运行、带 `.runtime` 与 `src` 的发布包（宿主进程内嵌 CPython 且为
  x64，且已加载 PySide6 并存在 QApplication 实例——一条龙 GUI 天然满足；本桥
  不要求用户安装任何 Python 或 Qt 环境）。宿主身份检查为：x64、已加载
  python3xx.dll、PySide6 调度上下文可用、注入后 `/status` 附着验证。
- 不支持：纯冻结 exe（无法注入）；非 3.11/3.12 的 CPython 未经核实，绑定解析
  失败会拒绝附着而不是硬跑。
- 原生程序的限制（如实说明）：超时只能返回"结果未知"，不能终止宿主内的线程
  （绝不 `TerminateThread`）；加载超时的远程路径内存保留到宿主退出；DLL 被
  pin 到宿主进程生命周期，从不主动卸载；控制面与桥的工作线程随宿主进程退出
  由操作系统回收，不做优雅关闭；宿主 GUI 退出事件循环后 QApplication 失效，
  此窗口内到达的新请求可能投递失败——桥会如实报错，不静默降级。
- 卸载：关闭宿主 GUI 即可。

## 安全语义

- 桥只反射真实 `ZContext`（`sys.modules` + `gc.get_objects()` 定位唯一实例，
  找不到或多个实例一律拒绝，不造假上下文），绝不构造新上下文、不调用
  `ctx.init()`、不执行任何 Python 源码字符串（无 PyRun/eval/exec）。
- 所有宿主读写经已加载 PySide6 的 context 队列投递到 GUI 主线程闭包内完成；
  排队超时跳过、执行中超时如实报 unknown，均不自动重试。闭包只触碰固定
  白名单属性与方法。
- 应用的常规执行入口为 `plugin.zzz.api.invoke`，接受 run、runGroup、pause、resume 和 stop；
  `accepted/submitted` 只代表请求已提交，不代表执行完成。`stop_running` 是
  逻辑停止（运行状态机收口），不代表后台工作线程已结束；确认窗口内未观察到
  停止则如实返回 `unknown`。
- 配置端只读写 `factory._config_cache[f"{instance_idx}_{group_id}"]` 真实缓存
  （不调用 `get_config` 懒创建，只读操作不落盘）；`configHash` 校验、写入与
  回读核验在同一个主线程闭包内完成，失败恢复快照。通知账号与密钥类字段值被
  屏蔽且禁止读写；路径、脚本、流水线、启动命令类字段禁止写入；值只接受安全
  简单标量与浅层集合。
- HTTP 仅监听回环；校验 Host 精确匹配、拒绝携带 Origin/Referer 的浏览器请求、
  常量时间令牌比较、请求大小与读写超时上限、并发连接上限；桥停止期间新请求
  一律拒绝。

## 错误码（控制面回执 / 注入器退出信息）

| 码 | 含义 |
| --- | --- |
| 0 | 启动成功（实际结果以 `/status` 验证为准） |
| 101/102/103/104 | ABI/端口/令牌过短/令牌含非可见 ASCII |
| 105 | 宿主没有可用的 PySide6 GUI 调度上下文（无 PySide6 或无现存 QApplication） |
| 110/111/112 | 无已加载 CPython / C API 解析失败 / 解释器未初始化 |
| 120/121/122 | WinSock 初始化 / socket / 绑定监听失败 |
| 130 | 桥已在启动、运行或停止中（拒绝双启动） |
| 140 | 控制面管道未就绪（15 秒内无实例） |
| 141/143/144 | 管道连接 / 写入 / 回执协议失败 |
| 142 | 管道服务器 PID 与显式目标不符（拒绝发送令牌） |

## 连接核对

连接后先核对桥状态和当前应用目录。已连接仅表示能够与宿主通信，应用初始化、游戏运行与业务结果应分别确认。已注册的固定入口应用不一定可单独运行。

## 技能与资料分层

采用 BetterGI 的领域入口、操作知识与按需资料结构，按一条龙自己的应用模型说明操作，不能只换软件名复用通用模板。

| 层次 | 入口 | 职责 |
| --- | --- | --- |
| 领域约定 | [zzz-assistant](skills/zzz-assistant/SKILL.md) | 区分应用、账号实例、配置组、运行上下文与游戏结果，选择相关资料。 |
| 按需操作 | [zzz-operator](skills/zzz-operator/SKILL.md) | 说明独立与内部应用、实例范围、缓存配置、执行停止、结果归属与故障判断。 |
| 专项说明 | 领域入口下的引用资料 | 解释配置尚未加载、逻辑停止与后台结束、稳定绑定及顺序等待的边界。 |

实际对象与调用来自当前契约和目录。多个账号实例不代表多个独立进程；没有缓存的配置不能被描述为丢失；最近应用结果和最近指令结果也不能混用。

接纳仅说明异步提交被接受，不证明业务完成。技能不会因为宿主曾经提供某项服务，就把画面操作、任意内部方法或配置构造描述成当前桥已支持的能力。源码、编译、文档检查与真实宿主执行分别说明。

## 渐进式披露与缺口补足

正常操作使用已有任务／应用目录、详情、配置与执行工具。新增能力摘要搜索和单项契约读取，区分清单登记与实时宿主声明，附来源、支持状态、契约或详情调用映射；搜索分页只给摘要，不展开所有结构。

运行时结构检查是独立的按需缺口入口，必须说明本轮常规接口的具体缺口证据；不随状态读取自动解锁，不作为常态操作或快捷任务准备。结构诊断只检查静态字典与参数元数据，不返回原始凭据、不执行未知方法或属性。

公共实现维护在 `packages/bridge-disclosure/`，从 `bridge/tools.json` 和插件清单生成本插件 `bridge/generated/`；独立拆仓构建使用随插件维护的生成文件。`bridge/build.cmd --production` 仅编译产品原生文件，不构建或运行夹具。构建与缺口结构检查不构成真实宿主或游戏执行验收。


动态补足还提供动作预览、一次性方法调用和已有字段修改。必须先取得桥根据真实目录缺口签发的凭据及现场成员凭据；预览不执行，执行只能提交绑定本次会话和参数的一次性计划，最长五分钟有效，重连清空。动态写工具保持按需、高风险、串行、禁止无人值守和自动重试，不进入常态流程或快捷任务。已有业务接口和明确限制继续生效，具体边界见源码公共模块说明。

## 本体对象与调用

`runtime.*` 枚举宿主自有模块、对象、方法、构造器和字段。搜索不调用业务 getter、不创建对象。`api.describe` 返回真实参数契约；直接数据用 `api.read`，方法、构造器、属性求值及字段写入用 `api.invoke` 并携带本条目的 `catalogVersion`。字段写入还需要当前 `valueVersion`，回读只证明内存状态；持久化应调用宿主保存方法。未支持的描述符保留不可调用原因。

参数可以按宿主参数名传递，或使用 `{$args: [...], $kwargs: {...}}` 传递位置及关键字参数。复杂返回值以 `{$object: objectId}` 保存在当前宿主会话，可用于后续参数。`runtime.objects.call/await/poll/release` 依次支持调用返回对象、提交协程、查询异步结果及释放引用。协程复用宿主当前事件循环，也可传入已获取的 `loopObjectId`；不会新建事件循环。`runtime.modules.import` 可显式加载宿主自有模块，加载会执行其初始化代码，随后刷新目录。不会接受 Python 源码字符串。

已有任务与设置专用接口继续提供实例、修订及运行回执检查。`relatedBusinessCall` 只是相关业务入口参考，不替换本体签名。方法返回与游戏任务完成分别核对；结果未知时不自动重放。

独立构建入口为 bridge/build.cmd --production，包含本插件 provider。公共运行时输入由主仓 packages/bridge-disclosure 生成并提交，独立桥仓使用已提交的 generated 文件。

后台形态按本机服务端口的真实进程身份定位，回调投递到宿主主线程现有 asyncio 循环；GUI 形态使用现有 Qt 循环。两者都不创建新的宿主实例，不把已有 MCP 工具当成本体能力范围。
