# dsh-noema-see 设计文档

> 把 RP2040 双轴云台 + UVC 相机包装成 DSH 的视觉/观察插件。
> 状态：draft v0.1（2026-11-15）
> 前置：[README.md](../README.md)（硬件/固件/实测）、[env.md](env.md)（环境）。

---

## 0. 决策摘要

| 决策 | 选择 | 理由 |
|---|---|---|
| 集成方式 | **DSH 原生 Cordis 插件**（不是 MCP） | 本工程 DSH 特供；Host 单例天然成立；直接用 `ctx.tools` / `ctx.attachments` / `ctx.jobs` / 权限钩子 |
| 单例 | **Host 作用域 `ctx.provide('gimbal', service)`** | 一个 Host 一个实例，所有 agent 共享；不再有 MCP 每 agent 一条 transport 的问题 |
| 并发 | **租约（Lease）= 锁信息 + 过期时间 + 心跳** | 你的方案；补了读写分离、心跳续租、`stop` 安全旁路 |
| 硬件 owner | **Python 子进程 `gimbald`**，插件是唯一 owner | 相机/COM 独占；帧环、PD、重连都在里面；TS 层不碰硬件 |
| 图片 | `ctx.attachments.saveImage` + `render` 返回 image block | DSH 原生、可持久化、按路由能力降级 |
| 长任务 | `ctx.jobs` + 租约心跳 | `track`/`scan` 不阻塞工具调用，用户可取消 |
| 工具面 | 设计 8 个工具（6 动作 + `status` + `stop`），P0 已落地 5 个 | 模型说“看/对准/跟住/拍”，不说“PWM=…” |

**硬约束**：插件必须挂在 **Host 根作用域**，不能挂进 agent preset。挂错时每个 agent 会各起一个 `gimbald`；插件启动时做作用域自检（不是 Host 根就报错或降级），OS 锁作为第二道防线（见 §4.3）。

---

## 1. 目标与非目标

### 目标

1. 多个 agent（含子 agent）安全共享同一套相机/云台，不会互相抢设备。
2. 工具调用低延迟、状态连贯：位置、当前模式、帧龄、租约持有者都可查。
3. 实时闭环（PD 跟随）跑在服务里，LLM 只发意图。
4. 相机隐私可控：默认不常开、空闲自动关、采集有明确状态。
5. 故障可恢复：相机/串口热插拔、`gimbald` 崩溃、Host 重启、租约泄漏。
6. 可以脱离 DSH 单独做 HIL 测试（复用 [scripts/step_response.py](scripts/step_response.py)）。

### 非目标

- 跨 harness 复用（Claude Code/Cursor 等）——明确不做。
- 网络远程访问、云端推流、录像归档。
- 替代 DSH 的权限/审批系统；只接入它。
- 在插件层做图像理解；理解交给模型（或服务内的轻量检测）。

---

## 2. 为什么是原生插件，不是 MCP

上一版讨论过 MCP；按“DSH 特供”这个前提，MCP 的收益（跨客户端复用、标准协议）不再是收益，而它的成本（每 agent scope 一条 transport、stdout 协议、60 s 超时、独立进程管理）还在。原生插件拿到：

- **单例天然成立**：`apply()` 每个 Host 只跑一次，`ctx.provide('gimbal')` 就是全局唯一服务。
- **工具注册直接进 `ctx.tools`**：权限策略、取消、历史、PTC 都走同一条管线。
- **`ctx.attachments`**：图片直接进 DSH 附件系统，按模型路由降级。
- **`ctx.jobs`**：`track`/`scan` 的后台任务、用户取消、owner 清理都是现成的。
- **没有协议包袱**：插件↔`gimbald` 的 NDJSON 只是内部 RPC，不用考虑第三方兼容。

代价是 TypeScript 插件代码和与 DSH API 的耦合；本工程接受。

**为什么硬件/感知留在 Python**：现有 `pico_lib`、OpenCV、YuNet、稳定判据都在 Python；Node 侧没有等价的 UVC/COM/ONNX 栈。边界这样切：**TS 拥有 DSH 语义（工具、租约、附件、job、权限），Python 拥有硬件与视觉**；`gimbald` 是内部子进程，不是协议边界。

---

## 3. 总体架构

```
┌──────────────────────────── DSH Host ────────────────────────────┐
│                                                                  │
│  Agent A ──┐                                                     │
│  Agent B ──┼── tool calls ──▶  dsh-noema-see (TS 插件)               │
│  subagent ─┘                     │                               │
│                                  │ ctx.see = GimbalService     │
│                                  │  ├─ LeaseManager（单例锁）      │
│                                  │  ├─ DaemonClient（JSON-RPC）    │
│                                  │  └─ tools（8 个）               │
│                                  │                               │
│                             stdio │ NDJSON                        │
│                                  ▼                               │
│                        gimbald (Python 子进程，唯一硬件 owner)     │
│                        ├─ camera 线程 + 帧环（25 fps）            │
│                        ├─ Pico 串口（20 ms 固件）                 │
│                        ├─ YuNet / 稳定判据 / 横滚校正              │
│                        ├─ PD 跟随 / look_at / scan 策略           │
│                        └─ 租约镜像 + 看门狗                        │
│                              │                                   │
└──────────────────────────────┼───────────────────────────────────┘
                               │ USB
                    UVC 相机 ──┴── Pico (COM) ── GP3/GP4 舵机
```

分层职责：

| 层 | 位置 | 职责 |
|---|---|---|
| 工具层 | TS 插件 | 参数校验、租约、取消、图片附件、错误呈现 |
| 策略层 | `gimbald` | PD、look_at、scan、死区、看门狗 |
| 感知层 | `gimbald` | 采集、帧环、YuNet、稳定判据、横滚坐标校正 |
| 设备层 | `gimbald` | 串口、PWM、软限位、固件上载/重连 |

---

## 4. 单例与生命周期

### 4.1 插件入口

```ts
export const name = 'gimbal'
export const inject = ['tools']          // attachments 可选，按需 ctx.get()

export function apply(ctx: Context, config: GimbalConfig) {
  const service = new GimbalService(ctx, config)
  ctx.provide('gimbal', service)
  ctx.effect(() => () => service.dispose(), 'dsh-noema-see.lifecycle')
  registerTools(ctx, service)            // 8 个工具，见 §6
}
```

`service` 在 Host 生命周期内唯一；工具通过闭包拿同一个实例，不经过 `ctx.get('gimbal')`（减少查找，也避免子作用域遮蔽）。`apply()` 里先做作用域自检：若插件被挂进 agent preset（每个 agent 一份），直接报配置错误并停止注册工具，避免出现“每个子 agent 一个相机进程”的隐蔽故障。

### 4.2 启动策略：惰性

- 插件加载时**不开相机、不开串口**，只创建 `GimbalService`（状态 `NOT_STARTED`）。
- 第一个需要设备的动词触发 `ensureDaemon()`（`look` 只需串口；`observe/capture/look_at/track/scan` 还需要相机）：
  1. 若已有子进程，复用；
  2. 否则 spawn `python -m gimbald --stdio`；
  3. 发 `hello`（协议版本、固件版本、设备能力）；
  4. 上载/确认固件、设置软限位、打开相机（`observe` 才需要）；
  5. 返回 ready，超时 10 s。
- `status` 不触发启动，只报告 `NOT_STARTED`。
- 空闲关相机：`idleStopMs`（默认 120 s）无工具调用 → 停跟踪、关相机（串口保持；`gimbald` 继续活着）；再过 `idleExitMs`（默认 10 min）退出子进程。相机 LED 熄灭，隐私友好。

### 4.3 两级单例

| 级别 | 机制 | 防什么 |
|---|---|---|
| L1 Host 内 | Cordis Host 作用域 + `ctx.provide` | 同一 Host 的多个 agent/subagent 各建一个服务 |
| L2 操作系统 | `gimbald` 启动时抢命名互斥量（ctypes 调 `CreateMutexW`，或独占锁文件 `msvcrt.locking`）并写 PID/启动时间 | 同一个用户起了第二个 `dsh web`、或上一个 `gimbald` 没退干净 |

L2 拿不到锁时：`gimbald` 以 `DEGRADED` 启动，`hello` 返回 `deviceLockedBy`；插件的工具调用统一返回 `GIMBAL_DEVICE_BUSY`，`status` 显示占用者 PID。**不做跨进程转发**（v1 明确不支持；需要多 Host 时再考虑本地命名管道代理）。

### 4.4 释放顺序（dispose）

1. 拒绝新租约；
2. 撤销所有租约 → 发 `stop`；
3. 取消 `track/scan` 的 job；
4. 停采集线程、关相机；
5. 发 `shutdown`，等 500 ms，terminate（Windows 上 `TerminateProcess`），再等 500 ms，强杀；
6. 清理锁文件。

### 4.5 启动流程（插件管理整个生命周期）

`GimbalService` 状态：`NEW → STARTING → READY ⇄ DEGRADED → STOPPING → STOPPED`。插件加载只做“轻启动”，设备在第一次动词时按需拉起；任何一步失败都留下结构化日志和可重试状态。

| 阶段 | 触发 | 动作 | 超时 | 失败后 |
|---|---|---|---|---|
| P0 加载 | profile 组合 | 校验配置；建 logger；`ctx.provide`；注册 8 个工具；写 `plugin.apply` | 同步 | 抛错 → 插件不激活（DSH 报配置错误） |
| P1 首次动词 | 工具调用 | 取租约；`ensureDaemon()` 单飞 | — | 释放租约，返回错误 |
| P2 拉起 daemon | P1 | 校验 python 存在；spawn `python -u gimbald.py --stdio --log-dir …`；读 `hello` | spawn 2 s / hello 10 s | 退避 1/2/5 s，最多 3 次；`DAEMON_START_FAILED` |
| P3 接 Pico | `hello` 内部 | 发现 → 打开 → 校验固件 →（必要时上载）→ 软限位/取反/速度 → `cur()` | 8 s | `PICO_*` 错误；daemon 仍 ready，Pico 状态 `CONNECTING`，后台重试 |
| P4 接相机 | 首个相机动词 | 发现 → 打开 → 读 3 帧 → 测 fps/亮度 | 5 s | `CAMERA_*`；`look` 仍可用；后台重试 |
| P5 就绪 | P3/P4 | 返回结果；租约继续 | — | — |
| P6 空闲 | 120 s 无调用 | 停跟踪、关相机；daemon 10 min 后退出 | — | — |
| P7 释放 | dispose | 撤租约 → `stop` → 关相机 → `shutdown` → kill | 3 s | 强杀；清锁 |

**单飞**：`ensureDaemon()` 返回同一个 promise；并发工具调用共享一次 spawn。失败后清空 promise，按退避重试。`gimbald` 自身用 OS 锁保证第二个实例不会碰硬件。

**幂等**：重复 `hello`、重复上载固件、重复设置限位都安全；Pico 固件在启动时复用 PWM 对象，重传不跳角。

**冷/热启动目标**：热（daemon 在、相机开）< 50 ms；温（daemon 在、相机关）0.3–1 s；冷（spawn + Pico + 相机）1.5–3 s。`status` 暴露 `startupPhase` 与 `lastStartupMs`。

**为什么不在插件加载时就开设备**：profile 启动时开相机既慢又侵犯隐私；而且设备可能根本没插。惰性启动让“加载插件”和“使用相机”解耦，也让 P2 的 spawn 失败不会拖垮 Host 启动。

### 4.6 设备发现与身份识别

**绝不信任 COM 号**。Pico 的身份是 `VID:PID=2E8A:0005` + USB 序列号，COM 只是当下的一条路径。

发现顺序（每次重连都走同一套）：

1. 缓存 `(serial, port)` 且该端口仍存在 → 打开验证；
2. `serial.tools.list_ports` 匹配 VID/PID，优先同 serial；
3. 缓存 port（可能是新设备，验证 `ver()`）；
4. 兜底：逐个 COM 打开、Ctrl-C、`print(ver())`，0.4 s/个（仅在没有其他线索时）。

验证：`ver()` 以 `gimbal-fw` 开头；`cur()` 两轴在 0–180；否则视为冷启动/固件丢失，`soft_reboot()` 后重传固件（版本以插件包内 `firmware/pico_fw.py` 为准）。每次成功/失败写 `pico.discover.*`，带 `port/serial/vidpid/latencyMs`。

相机身份：UVC `HD camera`（VID_349C&PID_2317），但 OpenCV DSHOW 不给 VID/PID；用 **索引扫描 0–4 + 帧验证**（尺寸、亮度 > 5、连续 3 帧）。缓存 `cameraIndex`；索引变化时重扫。打开失败/无帧 → `CAMERA_BUSY` / `CAMERA_NOT_FOUND`，日志写尝试过的索引与错误。

状态文件：`%DSH_HOME%/cache/dsh-noema-see/device.json` 只存 `{picoSerial, lastPort, cameraIndex, updatedAt}`，用于插件重载/重启后快速恢复；**不作为正确性依据**，只用来缩短发现时间。

### 4.7 失活、重连与用户可见行为

| 故障 | 检测 | 立即动作 | 恢复 | 工具行为 | 日志事件 |
|---|---|---|---|---|---|
| 相机读帧失败/拔掉 | 连续 5 帧失败或 2 s 无帧 | 停跟踪/扫描；相机状态 DOWN | 0.5/1/2/5 s 重开，上限 30 s | `observe/capture` → `CAMERA_OFFLINE`（带 retryAfterMs）；`look` 正常 | `camera.lost` / `camera.reopen.*` |
| 相机被占用 | 打开成功但 0 帧 / 打开报错 | 状态 DOWN | 退避重试 | 同上 | `camera.busy`（带尝试过的索引） |
| Pico 读写失败 | 连续 3 次错误或 1 s 超时 | 停运动；Pico 状态 DOWN | 按 §4.6 重发现；重开；`ver()`；必要时重传固件；重设限位 | `look/look_at/track/scan` → `DEVICE_OFFLINE`；`observe` 仍可用 | `pico.lost` / `pico.discover.*` / `pico.ready` |
| **COM 号变化** | 旧句柄读写失败 | 关闭旧句柄 | 按 serial/VID 找新口；重开；复用 `_cp/_ct` 不跳角 | 退避窗口内（≤2 s）工具等待后成功；否则 `DEVICE_OFFLINE` | `pico.port.changed`（old/new/serial） |
| USB 过流（两边同时掉） | Pico + 相机在 1 s 内都 DOWN | 全部停；进入 USB_SUSPECT | 2/5/10/20 s 重试，不风暴 | 全部 `DEVICE_OFFLINE`；`status` 提示查供电 | `usb.suspect_overcurrent` |
| daemon 崩溃 | 子进程 exit | 在途请求全部失败；撤销租约 | 1/2/5 s 重启，最多 5 次 | `DEVICE_OFFLINE`；`status` `DEGRADED` | `daemon.exit` / `daemon.restart` |
| Host 死 | daemon stdin EOF | 停运动、关相机、释放锁、退出 | 下次 Host 重新拉起 | — | `daemon.stdin_eof` |
| 插件重载 | dispose | 同 P7（可配置保留 daemon） | 新实例 attach 或重启 | 短暂 `STARTING` | `plugin.dispose` / `plugin.apply` |
| 租约到期 | Host sweep / daemon 镜像 | 停在当前位姿；撤销 | 下一个租约 | 原调用方拿到 `LEASE_EXPIRED`（若还在等） | `lease.expired` |
| 串口噪声/REPL 脏数据 | `ver()/cur()` 解析失败 | 重试一次；清输入缓冲 | 连续失败 → `pico.lost` | 同上 | `pico.protocol_error`（带原始行截断） |

**用户可见状态**：`see_status` 永远可调用（无锁、不启动设备），返回 `service`、`daemon`、`pico`、`camera`、`mode`、`lease`、`counters`、`lastError`、`startupPhase`。任何 `DEVICE_OFFLINE` 都带 `retryAfterMs` 与 `lastError.code`，模型能决定等还是换动作。

### 4.8 启动/重连时序

```
plugin.apply ──▶ (no device)
tool call ──▶ lease.acquire ──▶ ensureDaemon (single-flight)
                                   │
                                   ├─ spawn python -u gimbald.py --stdio
                                   ├─ hello {protocol:1} ──▶ daemon
                                   │     ├─ pico.discover (serial / VID:PID)
                                   │     ├─ pico.open ──▶ ver() / cur()
                                   │     ├─ firmware mismatch? upload ──▶ soft_reboot?
                                   │     ├─ lim() / set_invert() / set_speed()
                                   │     └─ hello.ok {pico:"COM8", fw:"..."}
                                   │
                                   └─ ready ──▶ verb (look / observe / capture)
                                                  ├─ camera.ensure (camera verbs)
                                                  └─ daemon.request ──▶ result
lease.release ◀──────────────────────────────────────────────────────┘
```

重连不重建插件/租约：daemon 内部把 Pico/相机状态切到 `CONNECTING`，在途运动命令返回 `DEVICE_OFFLINE`，后台恢复后 `status` 变回 `READY`；新的工具调用直接走已恢复的设备。

---

## 5. 租约（Lease）—— 核心

### 5.1 要解决的问题

相机和 COM 是独占资源；agent 会并发（父 agent、子 agent、PTC 调用、用户脚本）；`track` 是长任务。需要：

- 同一时刻只有一个“会动”的持有者；
- 持有者消失/卡死时自动释放（TTL）；
- 等待方知道谁占着、还要多久；
- 读操作（`observe`）不被长跟踪完全堵死；
- 紧急停止不能被锁挡住。

### 5.2 数据结构

```ts
type LeaseMode = 'exclusive' | 'shared'

interface LeaseOwner {
  agentId: string          // exec.agent?.id，缺失时用 tool:<callId>
  sessionId: string
  label: string            // 人类可读，如 "main / root"、"subagent #2"
  callId: string
}

interface Lease {
  token: string            // 128-bit hex，不暴露给模型
  mode: LeaseMode
  owner: LeaseOwner
  purpose: GimbalVerb      // observe | look | look_at | capture | track | scan
  acquiredAt: number
  expiresAt: number        // 无续租时的硬到期
  ttlMs: number
  maxHoldUntil: number     // 从 acquiredAt 起算的绝对上限
  renewable: boolean
  refs: number             // 同 owner 重入计数
}

interface LeaseRequest {
  owner: LeaseOwner
  purpose: GimbalVerb
  mode: LeaseMode
  ttlMs?: number
  waitMs?: number          // 排队等待上限，默认见 §5.6
  renewable?: boolean
}
```

### 5.3 状态机

| 当前状态 | 请求 | 结果 |
|---|---|---|
| FREE | exclusive | 立即授予 → EXCLUSIVE |
| FREE | shared | 立即授予 → SHARED(1) |
| SHARED(n) | shared | 立即授予 → SHARED(n+1) |
| SHARED(n) | exclusive | 排队/等待，直到 shared 全释放 |
| EXCLUSIVE（同一 owner） | 任意 | 重入，`refs++`（不重新计时） |
| EXCLUSIVE（其他 owner） | 任意 | 排队/等待 |
| 任意 | `stop` | **强制撤销**，不排队 |

规则：

- **exclusive 与 shared 互斥**；shared 之间可共存。
- 同 owner 重入：已有 lease 的模式与请求兼容时直接 `refs++`（shared 请求 shared、exclusive owner 请求任意）；不兼容则按新请求排队。
- 写优先（writer preference）：有 exclusive 在排队时，新的 shared 不再插队，避免饿死。
- `status` 不取锁，直接读快照；`stop` 走旁路（§5.8）。

### 5.4 获取流程

```
acquire(req):
  if req.purpose == 'status': 直接返回无锁
  if 同 owner 已持有且 mode 兼容: refs++ ; 返回同一 token
  if 可立即授予: 创建 lease, 启动到期计时, 返回 token
  else:
    if 等待队列满 (maxWaiters=8): throw GIMBAL_BUSY
    waiter = { req, deadline: now + waitMs }
    入队（写优先排序）
    await 被授予 或 deadline
      - 授予: 返回 token
      - 超时: 移出队列, throw GIMBAL_BUSY(holder, remainingMs)
```

`waitMs` 默认值：motion 1500 ms，shared 500 ms；上限 10 s。

### 5.5 释放

- 工具结束：`finally { release(token) }`。
- 工具被取消：`exec.signal` abort → `release(token)` + `daemon.cancel(callId)`。
- 租约到期：扫描器撤销（§5.7）。
- 插件 dispose / daemon 崩溃：全部撤销。
- `release` 只认 token；token 不匹配（旧调用、重复释放）→ 记 `LEASE_STALE`，不改状态。
- 释放后按队列顺序授予下一个兼容 waiter；授予失败（对方已取消）继续下一个。

### 5.6 动词 ↔ 租约映射

| 动词 | 模式 | TTL | 续租 | 说明 |
|---|---|---|---|---|
| `status` | 无 | — | — | 只读快照 |
| `stop` | 旁路 | — | — | 强制撤销 + 停 |
| `observe` | shared | 3 s | 否 | 读当前帧，不动 |
| `look` | exclusive | 5 s（动态 5–60 s） | 否 | 绝对/相对，默认等到位 |
| `look_at` | exclusive | 20 s（动态 10–60 s） | 否 | 闭环对准 |
| `capture` | exclusive | 30 s（动态 10–60 s） | 否 | 等稳 + 中值合成 |
| `scan` | exclusive | 120 s | 是（5 s/次，maxHold 10 min） | 后台 job |
| `track` | exclusive | 120 s | 是（5 s/次，maxHold 30 min） | 后台 job |

TTL 是“**没有续租时的硬到期**”，不是预期耗时；预期耗时由工具自己的 deadline 管（见 §6.3）。不变式：**verb deadline < TTL < maxHold**。TTL 必须大于 P99 耗时，否则正常调用会被误杀；deadline 必须小于 TTL，否则正常超时前租约就先到期了。

固定 TTL 只适用于可预期耗时的动词。`look` 的耗时随距离/速度变化（现有 80° 慢速就要 3.5 s，v=10 会到 9 s），所以运动型动词按请求**动态算 TTL**：

- `look`：`est = 梯形时长(最大轴距离, vmax, amax)`；`ttl = clamp(2*est + 3 s, 5 s, 60 s)`；`deadline = ttl − 1 s`。
- `look_at`：`ttl = clamp(timeoutMs + 5 s, 10 s, 60 s)`，`timeoutMs` 上限 30 s；`deadline = timeoutMs + 2 s`。
- `capture`：`ttl = clamp(settleMax + 2*(frames/fps) + 5 s, 10 s, 60 s)`，默认 30 s。

这样慢速/大角度不会在途中被租约打断，同时卡死时最多 60 s 一定释放。

### 5.7 到期与心跳

- Host 侧每 `sweepMs`（默认 500 ms）扫一次：`expiresAt <= now` → 撤销。
- 撤销动作：标记 revoked → 发 `daemon.request('lease.revoke', {token})` + `stop`（停在当前位姿，不继续走向目标）→ 授予 waiter → `ctx.emit('gimbal/lease-expired', {...})`。
- 长任务（`track/scan`）由 job 的心跳每 5 s `renew(token)`：`expiresAt = now + ttlMs`，但不得超过 `maxHoldUntil`。
- `gimbald` 只对**运动**动词保存 `{token, expiresAt}` 镜像（`observe` 不写），每 500 ms 检查：到期就停运动、退出跟踪模式，即使 Host 已死。镜像**不做第二套仲裁**——Host 的 `LeaseManager` 是唯一权威，这样共享 `observe` 不会和运动租约打架；运动结束/取消时 Host 显式 `lease.revoke` 清镜像。

### 5.8 安全旁路：`stop`

`see_stop` 不排队、不检查持有者，直接：

1. 撤销当前所有租约；
2. `daemon.stop()`（固件 `stop()`，瞬间停在当前角）；
3. 返回被撤销的持有者信息。

任何 agent 都能按这个“急停”。代价是别的 agent 可以打断你的跟踪；在单用户桌面上这是正确的取舍。日志记录 `actor`（谁按的），`status` 里可见。

### 5.9 租约可见性

`see_status` 返回摘要（不含 token）：

```json
{
  "lease": {
    "mode": "exclusive",
    "holder": "subagent #2 / track",
    "acquiredAt": "2026-11-15T03:40:12+08:00",
    "expiresInMs": 95000,
    "maxHoldInMs": 1750000
  }
}
```

`GIMBAL_BUSY` 错误里带同样的信息 + `retryAfterMs`，模型能自己决定等还是换动作。

### 5.10 为什么不是简单 mutex

| 需求 | 简单 mutex | 租约 |
|---|---|---|
| 持有者崩溃后释放 | 不能 | TTL 自动 |
| 长任务不阻塞观察 | 不能 | shared/exclusive 分离 |
| 知道谁占着、多久 | 不能 | holder + remaining |
| 公平 | 看实现 | FIFO + 写优先 |
| 急停 | 可能被挡 | 旁路 |

---

## 6. 工具面

### 6.1 工具列表

| 工具 | 参数（要点） | 返回 | 租约 |
|---|---|---|---|
| `see_status` | — | 设备/位姿/模式/租约/计数器 | 无 |
| `see_observe` | `image?: boolean=true`, `detail?: 'low'\|'high'` | 图（可选）+ 位姿 + 检测 + 稳定/帧龄 | shared |
| `see_look` | `pan?`, `tilt?` **或** `relative?: {dpan,dtilt}`（二选一），`speed?` | 实际到位位姿、耗时 | exclusive |
| `see_look_at` | `target: 'face'\|'center'\|{x,y}`, `timeoutMs?` | 对准残差、迭代次数、图（可选） | exclusive |
| `see_capture` | `frames?=15`, `settle?=true`, `detail?` | 稳定图 + 位姿 + 稳定耗时 | exclusive |
| `see_track` | `mode: 'face'\|'off'` | 启动返回 jobId；off 停止 | exclusive（job 持有） |
| `see_scan` | `pan:[a,b]`, `tilt?`, `step?` | contact sheet + 各方位列 | exclusive（job 持有） |
| `see_stop` | — | 被撤销的持有者 | 旁路 |

> P0 **已注册前 5 个**：`status/observe/look/capture/stop`（见 §17）；`look_at`/`track`/`scan` 是 P1/P2。

### 6.2 语义约定

- 角度一律 **API 度**（tilt 越大越向上，平视 35），和固件一致；文档里写清楚。
- `observe` 的坐标是**校正横滚后的归一化坐标** `[0,1]`；同时给像素坐标和图像尺寸。
- 所有返回都带：`pose`、`ts`（采样时刻）、`frameAgeMs`、`stable`（是否停稳）、`mode`。
- 绝对 `look` 是幂等的；相对 `look` 不是（明确写进描述）。
- `capture` 内部做“先判稳再拍 + 中值合成”，模型不需要自己轮询稳定。
- `track` 的“启动”是立即返回；停止用 `see_track(off)` 或 job 取消；租约到期也会停。

### 6.3 超时 / 取消 / 错误

- 每个动词有 `verbDeadlineMs`，且**必须小于它的租约 TTL**（留 1 s 余量，保证正常超时先于租约到期释放）。运动型动词的 TTL 按 §5.6 动态计算，`deadline = ttl − 1 s`；`observe` 固定 deadline 2 s；`scan`/`track` 由 job 管。超时先 `daemon.cancel` 再抛 `TIMEOUT`。
- 遵守 `exec.signal`：abort → 取消 daemon 当前命令 → 释放租约。
- 错误码：`GIMBAL_BUSY`（租约竞争）、`GIMBAL_DEVICE_BUSY`（L2 设备锁被另一个 Host 占用）、`LEASE_EXPIRED`、`LEASE_STALE`、`DEVICE_OFFLINE`、`CAMERA_BUSY`、`TIMEOUT`、`ABORTED`、`BAD_STATE`、`UNSUPPORTED`。
- 业务结果（例如“没找到脸”）**不是错误**，放在正常返回值里（`face: null`），模型可继续推理。

### 6.4 图片与模型路由

- `observe`/`capture` 通过 `ctx.attachments.saveImage({data, mediaType})` 保存，`render` 返回 `[text, image]`。
- 保存前检查当前路由是否支持图片（复用 `tool-fs/read-image` 的 `assertImageCapableRoute` 思路）；不支持则退化为“文本 + 检测结果”，并附一行说明，而不是报错。
- 尺寸：`detail:'low'` → 最长边 512；`high` → 720p；`capture` 固定 720p；JPEG q85。单图约 80–200 KB。
- `scan` 返回一张 contact sheet（8 格）而不是 8 张图，省 token。
- 图片 block 与文本同一条结果里；文本里写清 `attachmentId`/尺寸/位姿，便于后续引用。

### 6.5 工具描述（模型可见）

每个描述控制在 2–3 句，写清：

- 这个动词会**动**还是只**看**；
- 成功/失败的返回形状；
- 一个典型下一步（例如 `look_at` 失败时建议先 `observe`）。

描述进每次请求的 schema，token 成本要克制。

---

## 7. `gimbald`：协议与状态机

### 7.1 传输

- `stdin/stdout`，**NDJSON**（一行一个 JSON），协议版本 1。
- `stdout` 只走协议；日志一律 `stderr`（插件转发到 DSH logger，带 `[gimbald]` 前缀）。
- 不监听任何端口；不接受外部连接。

### 7.2 消息

```jsonc
// 请求
{"id": 7, "method": "capture", "params": {"lease": "…", "frames": 15}}
// 成功
{"id": 7, "ok": true, "result": {"pose": {"pan": 90, "tilt": 35}, "settleMs": 1250,
  "image": {"b64": "…", "mediaType": "image/jpeg", "width": 720, "height": 1280}}}
// 失败
{"id": 7, "ok": false, "error": {"code": "TIMEOUT", "message": "settle not reached", "data": {}}}
// 事件
{"event": "mode", "data": {"mode": "tracking", "target": {"x": 0.5, "y": 0.4}}}
```

方法：`hello`、`status`、`observe`、`look`、`look_at`、`capture`、`track.start`、`track.stop`、`scan.start`、`scan.stop`、`stop`、`cancel`、`lease.renew`、`lease.revoke`、`shutdown`。

每个运动请求都带 `lease` + `leaseExpiresAt`；`gimbald` 把它记为死手镜像（过期命令直接拒绝）。镜像不另做租约仲裁——Host 的 `LeaseManager` 是唯一权威，这样共享 `observe` 不会和运动租约打架；运动结束/取消时 Host 发 `lease.revoke`。

### 7.3 状态机

```
OFFLINE ──start──▶ IDLE ──verb──▶ BUSY ──done──▶ IDLE
                     │                              │
                     ├──track.start──▶ TRACKING ────┤
                     └──scan.start───▶ SCANNING ────┘
IDLE/TRACKING/SCANNING ──lease expire / stop──▶ HOLD（停在当前位姿）
HOLD ──新租约──▶ BUSY/TRACKING
```

- 同一时刻只有一条运动命令在跑（命令队列）；`observe` 不排队，直接读帧环最新帧。
- `TRACKING` 时 PD 线程以 10 Hz 写目标角；`look` 等命令在跟踪期间被拒绝（除非同一租约的 owner 先 `track(off)`）。

### 7.4 内部线程

| 线程 | 频率 | 职责 |
|---|---|---|
| capture | 25 fps @480p（或 8 fps @720p） | 取帧、时间戳、帧环（最近 8 帧） |
| control | 10 Hz | PD / look_at / scan 的目标角 |
| serial | 命令驱动 | 串口请求-响应，单一锁 |
| lease watch | 2 Hz | 到期停运动 |
| health | 1 Hz | 相机/串口存活、重连 |

### 7.5 错误与恢复

- 相机打不开（被别的进程占用）→ `CAMERA_BUSY`，附带占用提示（不猜进程名）。
- Pico 掉线（过流/插拔）→ 按 VID:PID 重连；`DEVICE_OFFLINE` 期间工具快速失败，`status` 显示 `reconnecting`。
- `gimbald` 崩溃 → 插件把所有 in-flight 标失败，按 1/2/5 s 退避重启（最多 5 次），期间 `DEVICE_OFFLINE`。
- Host 进程死 → `gimbald` 读到 stdin EOF → 停运动、关相机、释放锁、退出。

---

## 8. 并发、时序与延迟预算

| 环节 | 实测/估计 | 说明 |
|---|---|---|
| 串口往返 | 10–40 ms | `pico_lib.exec` |
| 固件 tick | 20 ms | 非阻塞梯形 |
| 相机帧 | 40 ms @25 fps | 480p |
| YuNet（480p） | 20–50 ms | CPU，待实测 |
| PD 环 | 100 ms | 10 Hz，跑在 `gimbald` |
| LLM 工具调用 | 0.5–3 s | 所以 **LLM 不进控制环** |

时间尺度：单次命令（ms–s）< verb deadline（2–29 s）< 租约 TTL（3–120 s）< maxHold（10–30 min）。租约 TTL 不是超时，别混；deadline 先到就取消并释放，TTL 只在调用方失联时兜底。

---

## 9. 权限、隐私与安全

- 工具统一 `gimbal_` 前缀；用户/预设可用 DSH 的工具策略整体允许或拒绝。
- 相机默认惰性：插件加载不开相机；`status` 显示 `camera: off`。
- `capture`/`observe` 才出图；图片进 DSH 附件，不进临时目录长期留存。
- 空闲自动关相机（120 s），`gimbald` 再过 10 min 退出。
- 不做录像、不做网络监听、不读文件系统（除了模型/固件路径）。
- 日志脱敏：不打印 token；只打印 holder 的 label。
- `stop` 是安全旁路，允许任何 agent；记录 actor。

---

## 10. 配置

```ts
interface GimbalConfig {
  python: string                 // 绝对路径，Python 3.11
  daemonModule?: string          // 默认 'gimbald'
  cwd?: string                   // 默认插件包目录
  env?: Record<string, string>   // PYLIBS / PICO_PORT 等

  camera?: {
    index?: number               // 默认 0
    width?: number               // 默认 640（working set），capture 可切 1280
    height?: number
  }
  serial?: { port?: string; auto?: boolean }   // auto: 按 2E8A:0005 找

  limits?: { pan: [number, number]; tilt: [number, number] }
  motion?: { vmax?: number; amax?: number }

  lease?: {
    sweepMs?: number             // 500
    waitMs?: { exclusive?: number; shared?: number }  // 1500 / 500
    maxWaiters?: number          // 8
    defaults?: Partial<Record<GimbalVerb, number>>
    maxHoldMs?: { track?: number; scan?: number }
  }
  idleStopMs?: number            // 120000
  idleExitMs?: number            // 600000

  image?: { lowEdge?: number; highHeight?: number; quality?: number }
  logLevel?: 'debug' | 'info' | 'warn' | 'error'
}
```

安装与挂载（标准包，不再手工 insert）：

```powershell
dsh plugin --profile web add link:C:/Users/ikaros/Desktop/dsh-noema/plugin/dsh-noema-see
# 重启宿主（HMR 通常已热加载）
```

包内 `cordis.patch.yml` 声明挂载项，`name` 必须是包名：

```yaml
- insert:
    - id: dsh-noema-see
      name: dsh-noema-see
      config:
        python: 'C:/Users/ikaros/AppData/Local/Programs/Python/Python311/python.exe'
        cwd: 'C:/Users/ikaros/Desktop/dsh-noema/input/see'
        logDir: 'C:/Users/ikaros/.dsh/logs/dsh-noema-see'
        camera: 0
        limits: { pan: [12, 168], tilt: [22, 158] }
        motion: { vmax: 45, amax: 140 }
        logLevel: debug
```

---

## 11. 工程结构（从当前工作区演进）

实际采用**免构建 ESM**（`index.mjs`），不引入 `src/` + tsdown：插件只 import Node 内置模块，加载器按包名解析；这样改一行不需要构建链。

```
input/see/                       # 硬件本体（rig root）
├─ README.md                     # 器官契约
├─ HARDWARE.md                   # 接线 / 固件 / 机械极限 / 实测
├─ DESIGN.md                     # 本文件
├─ env.md                        # 运行环境
├─ firmware/                     # pico_fw.py / pico_lib.py / sim_trapezoid.py
├─ scripts/                      # CLI/标定工具
└─ models/yunet.onnx

plugin/dsh-noema-see/            # 可安装插件包
├─ package.json                  # name: dsh-noema-see；dsh.bundle.patch
├─ cordis.patch.yml              # 包自带的挂载层（name: dsh-noema-see）
├─ README.md
├─ index.mjs                     # apply / provide / LeaseManager / DaemonClient / 5 个工具
├─ daemon/
│  └─ gimbald.py                 # NDJSON v1；发现/重连/相机/稳定/YuNet/死手镜像
└─ test/
   ├─ mock-apply.mjs             # 无硬件：加载、provide、注册、status
   ├─ lease.mjs                  # 租约契约：独占/共享/重入/排队/TTL
   └─ integration.mjs            # 真机：插件↔daemon 全链路
```

安装后 `%DSH_HOME%/profiles/web/package.json` 的 `dependencies` 出现 `dsh-noema-see: link:…`，`dsh.profile.bundles` 出现 `dsh-noema-see`；`node_modules/dsh-noema-see` 是指向工作区的 Junction。profile 自己的 `cordis.patch.yml` **不应**再有同 id 的 insert。

[firmware/pico_lib.py](firmware/pico_lib.py) 保留为“设备驱动”，`gimbald` 直接 import；不把它挪进包内，避免和现有脚本断裂。

---

## 12. 测试策略

### 单元

- `LeaseManager`：授予/重入/排队/写优先/到期/心跳/撤销/陈旧 token。
- 假时钟推进，不 sleep。
- `protocol.ts` 编解码；错误码映射。

### 集成（假 daemon）

- 脚本化的假 `gimbald`（独立进程，按脚本回包；Node/Python 均可）：验证工具参数、图片附件、取消、超时、重启。
- 并发用例：两个 owner 同时 `look`，第二个拿 `GIMBAL_BUSY`，TTL 到期后可获得。

### 真机 HIL

- 复用 [scripts/step_response.py](scripts/step_response.py) 的测法：位置曲线 + 相机累积位移拟合，确认租约/取消不影响运动质量。
- 拔插 USB、杀 `gimbald`、Host 强退，验证锁释放与重连。

### E2E（DSH 内）

- 主 agent + 子 agent 抢锁；`stop` 旁路；`track` job 取消；`observe` 在图/文路由下的降级。

---

## 13. 交付阶段

| 阶段 | 内容 | 验收 |
|---|---|---|
| P0 | 插件骨架、`GimbalService`、`LeaseManager`、JSONL 日志、启动状态机、假 daemon、`status` | ✅ 已落地（2026-11-15）：lease contract 通过；HMR 后 heartbeat 可见 |
| P0.5 | `gimbald` 设备发现/身份缓存/重连、结构化日志、hello/status/look/observe/capture | ✅ 已落地：daemon `--selftest`、Node integration、DSH 内实调均通过 |
| P1 | 图片附件、`look` 动态 TTL、真实相机取图 | ✅ 图片/动态 TTL 已落地；`look_at`/`track`/`scan` 待做 |
| P2 | `look_at`、`track`（job + 心跳）、`stop`、空闲关相机 | 10 Hz 跟随稳定；job 取消释放；`stop` 可打断 |
| P3 | `scan`、contact sheet、skill、崩溃恢复、HMR 连续性 | 拔插/崩溃/重连；技能可被模型正确调用 |

---

## 14. 开放问题（需要拍板）

1. **`track` 用 job 还是“模式租约”？** 我倾向前者（DSH 原生、用户可取消），但 job 的 owner 清理要写对。
2. **`observe` 是否允许 shared？** 需求是“所有智能体先抢锁”；strict 模式更简单，但跟踪期间别人看不到画面。当前设计是 shared 读写分离，可配置回 strict。
3. **`stop` 旁路**是否接受“任何 agent 都能打断别人”？安全上我认为必须接受；如果你要限制，可加“仅当前 holder 或用户”。
4. **多 Host 进程**：v1 直接 `DEGRADED` 报错，还是做本地管道代理？
5. **默认图像尺寸**：`observe` 默认 512 还是 720p？取决于当前模型路由的视觉 token 预算。
6. **HMR**：插件热重载时是否保留 `gimbald`（不断电/不丢位姿）？v1 先不保留，P3 再做 attach。

---

## 15. 日志系统

目标：不靠复现也能定位“哪一次调用、哪个设备、哪一步、为什么失败”；插件和 daemon 的日志能在一条时间线上对上；不泄露图像内容与 token。

### 15.1 两个 sink

| sink | 写入者 | 用途 |
|---|---|---|
| DSH logger（`ctx.logger`） | 插件 | 用户/开发者可见的 warn/error；带 `[gimbal]` 前缀，进 Host 日志与 Web 控制台 |
| JSONL 文件 | 插件 + daemon 各自写 | 完整事件流、事后分析；daemon 独立写，插件崩了也不丢 |

目录：`%DSH_HOME%/logs/dsh-noema-see/`

- `plugin.jsonl`：插件生命周期、租约、工具调用、daemon 客户端的请求/响应摘要。
- `daemon.jsonl`：设备发现/重连、协议错误、运动命令、相机状态、daemon 内部异常。
- 轮转：单文件 5 MB，保留 5 份（每 sink 约 25 MB）；启动时写 `component.start`，退出写 `component.stop`。
- 写入：每行一次 `append` + flush（量小，换来崩溃前的最后一行）；daemon 的 stdout 只走协议，绝不写日志。

### 15.2 统一字段

```json
{
  "ts": "2026-11-15T03:55:12.345+08:00",
  "level": "info",
  "component": "plugin",
  "event": "verb.end",
  "runId": "7f3a1c2e",
  "sessionId": "session-…",
  "agentId": "…",
  "callId": "call_…",
  "lease": "ab12cd34",
  "verb": "look",
  "rid": 17,
  "durationMs": 1234,
  "device": { "pico": "COM8", "camera": 0 },
  "pose": { "pan": 90, "tilt": 35 },
  "error": { "code": "DEVICE_OFFLINE", "message": "…" },
  "retry": { "attempt": 2, "backoffMs": 1000 },
  "detail": { }
}
```

- `runId`：插件实例，8 hex；daemon 从 `hello` 里拿到并写入自己的日志。
- `callId`：来自 `exec.callId`；daemon 的请求参数带 `meta {sessionId, agentId, callId, lease}`，日志原样记录。
- `lease`：token 前 8 位（不可逆推出完整 token）。
- `rid`：daemon JSON-RPC 请求 id，插件与 daemon 两端都记，用来对齐。
- `detail` 只放小字段（端口、索引、尺寸、字节数、重试次数），禁止图像/base64/凭证。

### 15.3 级别与事件目录

| 级别 | 何时 |
|---|---|
| `error` | 工具最终失败；设备重试耗尽；daemon 崩溃；配置无效；租约到期时仍在运动 |
| `warn` | 一次重试成功；COM 变化；相机重开；固件重传；USB 疑似过流；租约竞争 |
| `info` | apply/dispose；daemon spawn/ready；设备 attach；verb start/end；租约 acquire/release；空闲关相机；模式切换 |
| `debug` | JSON-RPC 帧摘要（method/rid/字节数）；发现尝试；health tick |

事件目录（节选）：

| event | level | 关键字段 |
|---|---|---|
| `plugin.apply` / `plugin.dispose` | info | config 摘要（python、limits、lease 默认值） |
| `daemon.spawn` / `daemon.ready` / `daemon.exit` | info/error | pid、startupMs、exitCode、signal |
| `daemon.request` / `daemon.response` | debug | rid、method、bytes、durationMs |
| `pico.discover.start` / `.found` / `.none` | info/warn | ports、hwids、serial、latencyMs |
| `pico.open.ok` / `pico.port.changed` | info/warn | old、new、serial |
| `pico.firmware.check` / `.uploaded` | info | bundledVersion、deviceVersion、uploadMs |
| `pico.ready` / `pico.lost` | info/error | pose、limits、reason |
| `camera.discover.start` / `.open.ok` / `.busy` / `.lost` | info/warn/error | index、size、fps、mean、error |
| `lease.acquire` / `.release` / `.expired` / `.busy` | info/warn | owner、purpose、mode、ttlMs、remainingMs |
| `verb.start` / `verb.end` | info | verb、pose、durationMs、error |
| `usb.suspect_overcurrent` | warn | picoDownAt、cameraDownAt、retryPolicy |
| `health` | info/debug | uptime、fps、pico、camera、mode、leaseRemainingMs |

### 15.4 关联与排障

一次失败调用在文件里应能按 `callId` / `rid` 串起来：

```
plugin  verb.start      callId=… verb=look
plugin  daemon.request  rid=17 method=look
daemon  pico.write.error rid=17 …
daemon  pico.lost        reason=serial-timeout
daemon  pico.discover.found port=COM12 serial=…
daemon  pico.ready
daemon  response        rid=17 ok=false code=DEVICE_OFFLINE
plugin  verb.end        callId=… durationMs=2100 error=DEVICE_OFFLINE
```

`see_status` 返回 `lastError`（最近一次错误码、时间、事件）与计数器（`verbs`、`errors`、`busy`、`expired`、`daemonRestarts`、`picoReconnects`、`cameraReconnects`、`deviceDowntimeMs`），不必翻日志就能看个大概。

### 15.5 隐私与体积

- 不记录图像字节/缩略图；只记 `width/height/bytes/mediaType`。
- 不记录 token、凭证、完整路径中的用户名（日志目录本身除外）。
- 协议帧只记 method/rid/字节数；不记 image base64。
- 日志目录创建失败时降级为只写 DSH logger，并 warn 一次，不影响功能。

---

## 16. 风险

| 风险 | 影响 | 缓解 |
|---|---|---|
| VBUS 过流掉线 | 跟踪中断、COM 变号 | 按 VID 重连；限速/限加速度；建议独立 5V |
| 模型路由不支持图片 | `observe` 只剩文字 | 结构化检测优先；明确提示 |
| 用户脚本直连相机/COM | 设备被占 | `CAMERA_BUSY` 明确报；后续脚本改走 daemon |
| 租约泄漏 | 别人一直 BUSY | TTL + 心跳 + `stop` + status 可查 |
| 20° 横滚 | 控制轴耦合 | 服务内旋转误差向量，不裁图 |
| 相机延迟 0.1–0.2 s | 光学时间轴对不上 | 控制环只用编码器/固件时间，光学仅验证 |

---

## 17. 实现状态与挂载（2026-11-15）

### 17.1 已落地

| 项 | 状态 |
|---|---|
| Host 单例 `ctx.see`、`LeaseManager`、`DaemonClient` | ✅ `plugin/dsh-noema-see/index.mjs`（免构建 ESM） |
| 工具：`see_status/observe/look/capture/stop` | ✅ 已在 DSH 会话实调（含图片附件） |
| `gimbald` v0.1.0：hello/status/look/observe/capture/stop/lease.* | ✅ `--selftest` + Node integration |
| 设备发现/身份缓存/重连 | ✅ Pico 按 serial→VID:PID→缓存口→探测；相机索引扫描 + 帧验证 |
| JSONL 日志 + heartbeat | ✅ `%DSH_HOME%/logs/dsh-noema-see/{plugin,daemon}.jsonl` |
| 打包 + 安装 + HMR | ✅ 标准包（`dsh.bundle.patch`）+ `dsh plugin add link:`；bundle 层挂载 |
| 图片附件 | ✅ `ctx.attachments.saveImage` + image block |

### 17.2 实测

- daemon 冷启动（hello）：~170 ms；含 Pico 上载的首个 `look`：~1.9 s。
- 相机首次打开：~1 s，25 fps；`look` 10°/10°：~0.7 s；`capture` 7 帧：~0.46 s（静止场景）。
- HMR 重载：`plugin.dispose` → daemon `shutdown`（~400 ms）→ 新 `plugin.apply`；Host pid 16152 不变，runId 由 `adaad085` 变为 `f768fef7`。
- 观察到的日志关联：`plugin.verb.end` 的 `callId` ↔ daemon `daemon.request/response` 的 `rid` ↔ `verb.start/end` 的 `lease` 前缀，能在同一时间线上串起一次调用。
- 日志时间戳统一为 UTC ISO-8601（`Z`），插件与 daemon 同一时间线；迁移后的新 daemon（runId `e7dc19e3`）已按 UTC 记录。
- **打包迁移**（2026-11-15）：`dsh plugin --profile web add link:…` 把 `dsh-noema-see` 写入 profile `dependencies` 与 `dsh.profile.bundles`；`node_modules/dsh-noema-see` 为 Junction（realpath 指向工作区）。安装后 HMR 重新 apply（runId `e7dc19e3`，Host pid 21312 不变），`see_look`/`see_observe` 实调成功；daemon 从包路径启动，`pico.ready` 仍是 COM8，`detector.ready` 的模型路径仍指向 `C:\Users\ikaros\Desktop\dsh-noema\input\see\models\yunet.onnx`，说明 `parents[3]` 经 realpath 解析正确。
- `--dump-config` 组合结果里 `id: dsh-noema-see` **恰好 1 条**，来自 bundle 层；迁移后 profile 自己的 `cordis.patch.yml` 与迁移前备份**逐字节一致**（手工 insert 已删除）。

### 17.3 安装与挂载（标准包）

插件现在是标准 DSH 插件包，不再手工 insert：

- `plugin/dsh-noema-see/package.json`：`name: dsh-noema-see`，`dsh.bundle.patch: ./cordis.patch.yml`。
- `plugin/dsh-noema-see/cordis.patch.yml`：`name: dsh-noema-see`（包名，不是路径）+ 原配置。

```yaml
- insert:
    - id: dsh-noema-see
      name: dsh-noema-see
      config:
        python: 'C:/Users/ikaros/AppData/Local/Programs/Python/Python311/python.exe'
        cwd: 'C:/Users/ikaros/Desktop/dsh-noema/input/see'
        logDir: 'C:/Users/ikaros/.dsh/logs/dsh-noema-see'
        camera: 0
        limits: { pan: [12, 168], tilt: [22, 158] }
        motion: { vmax: 45, amax: 140 }
        logLevel: debug
```

安装/卸载：

```powershell
dsh plugin --profile web add link:C:/Users/ikaros/Desktop/dsh-noema/plugin/dsh-noema-see
# 重启宿主（HMR 通常已热加载）

dsh plugin --profile web remove dsh-noema-see
```

安装后应满足：

- profile `package.json` 的 `dependencies` 出现 `dsh-noema-see: link:…`，`dsh.profile.bundles` 出现 `dsh-noema-see`；
- `node_modules/dsh-noema-see` 是指向工作区的 Junction，`daemon/gimbald.py`、`models/yunet.onnx`、`firmware/` 都能找到；
- `--dump-config` 里 `id: dsh-noema-see` 恰好一条；
- 「已安装插件」列表读的就是 profile dependencies，因此会出现 `dsh-noema-see`。

**列表简介**：Host 通过 `<包名>/package.json` 读 manifest 的 `description` 来显示「已安装插件」的简介；`exports` 必须导出 `./package.json`（本包已加）。只导出 `"."` 的包在列表里只有标题、没有简介。中文简介放在 `locale/zh.json`（英文 `locale/en.json` 作为回退），`exports` 还必须导出 `./locale/*`，`files` 要包含 `locale`。这个元数据读取不依赖插件重载，刷新页面即可重新读取。

**不要再在 profile 自己的 `cordis.patch.yml` 里保留同 id 的 insert**，否则挂两次。迁移前的备份在 `data/out/profile-web-backup-20261115-060440/` 与 `data/out/cordis.patch.web.bak.yml`。

**HMR 注意**：只有**组合后的配置实际变化**才触发重载；只改注释不触发。改 `index.mjs` 源码不会自动重载（`hmr.root` 为空），而且即使改配置触发了 dispose/apply，Node 的 ESM 缓存也可能继续复用旧模块——**改源码后可靠生效的方式是重启 Host**。

### 17.4 复现命令

```bash
# 硬件自测（不动 DSH）
python plugin/dsh-noema-see/daemon/gimbald.py --selftest --log-dir .logs/see-selftest --camera 0

# 租约契约 / 无硬件加载
node plugin/dsh-noema-see/test/lease.mjs
node plugin/dsh-noema-see/test/mock-apply.mjs

# 插件↔daemon 全链路（必须在宿主级运行；沙箱内 Node 的 pipe spawn 会被 EPERM 拒绝）
node plugin/dsh-noema-see/test/integration.mjs
```

### 17.5 已知差距（下一阶段）

- `see_look_at` / `see_track` / `see_scan` 尚未注册；模型当前只有 5 个工具。
- 图像固定 640×480（旋转后 480×640），`detail` 参数暂不降采样。
- 首次 `observe` 可能早于 Pico 后台就绪，返回 `pose unknown`；下一次即恢复（P1 可让 observe 等 Pico ≤1 s）。
- daemon 的 `lease.renew` 已实现，Host 尚未使用（留给 `track` 心跳）。
- 多 Host 的 L2 命名互斥量未实现：第二个 Host 会各自 spawn，靠相机/COM 打开失败暴露为 `CAMERA_BUSY` / `DEVICE_OFFLINE`。
- 相机失活、Pico 失活、COM 变化的重连代码已写，但尚未做**拔插实测**（P1 用真机拔插验证）。
- 空闲关相机 / daemon 空闲退出（`idleStopMs` / `idleExitMs`）只有配置项，尚未接上定时器（P1）。
- 本次迁移**没有强制完整 Host 重启**（HMR 已把包热加载并实调通过）；冷启动验证留给下一次重启。
