# DSH-Proxy —— 让 DeepSeek Harness 不开 TUN 也能走代理

[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![platform](https://img.shields.io/badge/platform-Windows-lightgrey)

参考同目录的 `agy_proxy`（Antigravity 的免 TUN 代理补丁）做的另一套实现，目标同样是：
**只让这一个应用走代理、不接管系统流量、不开 TUN、不需要管理员权限。**

```
dsh-proxy\
├─ dsh-proxy.cmd              ← 双击这个启动（会先起本地代理桥，再拉起 DSH）
├─ install-shortcut.ps1       ← 可选：在桌面创建快捷方式
├─ config\dsh_proxy.json      ← 唯一需要改的文件：代理端口
├─ src\
│   ├─ launcher.ps1           ← 启动器：读配置 → 起桥 → 注入代理参数/环境变量 → 启动 → 收摊
│   ├─ bridge.mjs             ← 本地代理桥：127.0.0.1 上的免认证 HTTP 代理 → 转发到你的上游
│   ├─ node-proxy.cjs         ← 可选：Node 层补丁（DSH 会过滤 NODE_OPTIONS，见第 6 节）
│   └─ selftest.mjs           ← 链路自检：确认“桥 → 上游 → 外网”通不通
├─ test\                      ← 自测用的小工具（SOCKS5 桩服务、假应用）
└─ native\                    ← 可选：DLL 级 Hook 版本（实验性，需自备编译器，见文末）
```

---

## 1. 为什么这里不是 DLL 注入

Antigravity 需要 DLL 注入，是因为它内部跑的是 **Go 编译的 agent 二进制**，这类程序既不看系统代理、也不看环境变量，只能在 Winsock 层拦。

DeepSeek Harness 不一样，实测（Electron 44.7.0 / Node 24.21.0）它的流量分三层：

| 网络栈 | 谁在用 | 怎么接管 | 实测结论 |
|---|---|---|---|
| Chromium | 界面、渲染进程、`net` 模块、页面 WebSocket | 启动参数 `--proxy-server=` | ✅ 生效 |
| Node 24 · `fetch` | agent 运行时里的模型调用（如 Gemini / OpenAI 兼容接口） | `NODE_USE_ENV_PROXY=1` + `HTTPS_PROXY=` | ✅ 生效；只支持 http(s) 代理，不支持 socks5、不支持认证 |
| Node 24 · `ws` | 运行时到 `harness.deepseek.com` 的会话中继 | 无（Electron 过滤 `NODE_OPTIONS`，`--require` 进不去） | ⚠️ 直连，见第 6 节 |

所以这里用一个**本地代理桥**把前两层统一：桥监听 `127.0.0.1:17890`（免认证、只绑回环），对上游支持
SOCKS5 / HTTP、支持用户名密码、域名交给上游解析。**模型调用这条主链路是走代理的**，不需要改安装目录、
不需要编译器，也不会因为 DSH 升级而失效。

> 代价：DLL 方案能覆盖“连环境变量都不看的原生模块”，脚本方案不能。真遇到这种流量，见文末 `native\`。

## 2. 工作原理

```
                    ┌────────────────────────────────────┐
DeepSeek Harness    │  Chromium 层     --proxy-server     │──┐
                    │  Node fetch      NODE_USE_ENV_PROXY │  │    ┌───────────────────┐    ┌──────────────┐
                    │  Node ws(会话中继) ─────────────────┼──┼──▶ │ bridge.mjs        │───▶│ 你的代理软件  │──▶ 外网
                    └────────────────────────────────────┘  │    │ SOCKS5 / HTTP      │    │ 127.0.0.1:7892│
                                    直连（不走桥，见第 6 节）  │    │ 支持账号密码        │    └──────────────┘
                                  127.0.0.1 / localhost ──────┘    └───────────────────┘
                                  （本地服务直连，绝不进上游）
```

桥对 `localhost` / `127.0.0.1` / `::1` 目标一律直连，避免把 DSH 和它自己本地服务之间的 WebSocket 送进代理。

## 3. 快速开始

1. 打开 `config\dsh_proxy.json`，把 `proxy` 改成你代理软件的地址：

   ```json
   "proxy": { "type": "socks5", "host": "127.0.0.1", "port": 7892, "username": "", "password": "" }
   ```

   - Clash / Clash Verge 的「混合端口」（常见 7890 / 7892）`socks5`、`http` 都能填；
   - V2RayN 的 SOCKS 一般是 10808、HTTP 是 10809，**要填 socks 就用 10808**；
   - 上游需要认证时填 `username` / `password`（这是脚本方案相比 DLL 之外的一个好处：认证不受限）。

2. **先把已经在运行的 DSH 完全退出**（托盘图标也要退）。DSH 是单实例应用，已有一个实例时新参数不会生效。

3. 双击 `dsh-proxy.cmd`。窗口里会依次打印：代理桥就绪 → 自检结果 → 启动 DSH → DSH 退出后自动关闭桥。

4. 嫌每次都要双击这个 cmd，就运行一次 `install-shortcut.ps1` 建个桌面快捷方式：图标取自 DSH、控制台最小化启动、DSH 退出后自动收摊。想删掉用 `-Remove`。

   已经在运行时再双击不会报错（会提示“已经在运行”）；DSH 已退出但上次的桥还占着端口时，启动器会自动清理残留。

只想验证代理通不通、不启动 DSH：

```powershell
.\dsh-proxy.cmd -DryRun
```

## 4. 配置项

| 字段 | 默认 | 说明 |
|---|---|---|
| `proxy.type` | `socks5` | `socks5` 或 `http` |
| `proxy.host` / `proxy.port` | `127.0.0.1` / `7892` | 上游代理地址 |
| `proxy.username` / `password` | 空 | SOCKS5（RFC1929）或 HTTP Basic 认证 |
| `bridge.port` | `17890` | 本地桥监听端口；被占用时改这里 |
| `chromium.append_proxy_switch` | `true` | 是否给 Chromium 追加 `--proxy-server` |
| `node_preload` | `false` | 预加载 `node-proxy.cjs`；对普通 node 子进程有效，对 DSH 无效（见第 6 节） |
| `timeouts.connect_ms` | `8000` | 连接上游超时 |
| `log_level` | `info` | `debug` 会记录每条被代理的连接 |
| `log.dir` | 空 | 空 = `%LOCALAPPDATA%\dsh_proxy\logs` |
| `runtime.node` | 空 | 指定跑桥的 node.exe；空则用系统 node，再兜底用 DSH 自带 Node 24 |
| `app.path` | DSH 安装路径 | 主程序路径，装到别的盘时改这里 |
| `app.args` | `[]` | 追加给 DSH 的启动参数 |

命令行参数（传给 `dsh-proxy.cmd`）：

```
-DryRun         只做自检，不启动 DSH
-Config <路径>   用另一份配置文件
-Port <端口>     覆盖 bridge.port
-NoSwitch        不给 Chromium 加 --proxy-server（只保留 Node 环境变量）
-NoEnvProxy      不给 Node 设环境变量（只保留 Chromium 参数）
```

## 5. 日志与排障

日志位置：`%LOCALAPPDATA%\dsh_proxy\logs\bridge.log`（`log_level=debug` 时能看到每条 `CONNECT host:port`）。

| 现象 | 原因 / 处理 |
|---|---|
| 端口 17890 已被占用 | 上次的桥没退干净，或另开了一份：换 `bridge.port`。新版启动器会自动清理自己的残留桥 |
| 报 `bad option: --proxy-server=...` | 环境里有 `ELECTRON_RUN_AS_NODE=1`（某些 IDE / 自动化工具会设置），DSH 会退化成纯 Node 模式。启动器已自动清理，若仍出现请检查是从哪个终端启动的 |
| 自检 `[FAIL]` + `连接上游 127.0.0.1:xxxx 失败` | 代理软件没开、端口填错 |
| `上游不是 SOCKS5（收到版本 72）` | 填到了 HTTP 端口（V2RayN 10809）：把 `type` 改成 `http` |
| `上游认证失败` | `username` / `password` 不对 |
| `上游拒绝连接 xxx:443：主机不可达` | 代理规则里把该域名走了 DIRECT 但直连失败，检查代理软件的分流规则 |
| DSH 能开但模型调用转圈 | 多半是启动前 DSH 已在运行（单实例），新参数没生效：完全退出后重试 |
| 想让某类流量直连 | 目前桥只对回环直连；需要域名级分流时，把你代理软件的规则配好（桥是透明转发，规则在上游生效） |
| 日志里没有 `generativelanguage.googleapis.com` | 模型调用还没发生（没发消息），或 `NODE_USE_ENV_PROXY` 没生效：用 `-DryRun` 复核 |

日志里 `CONNECT xxx:443 -> socks5 ...` 每行就是一条被代理的请求。想确认“有没有漏网之鱼”，可以看
`Get-NetTCPConnection` 里该进程有没有**非回环**连接。

## 6. 已知边界：ws 会话中继直连

实测：agent 运行时用 `ws` 库长连 `harness.deepseek.com`（DeepSeek 自己的会话中继）。`ws` 不读
`HTTPS_PROXY`，自己建 socket 做 TLS 升级，所以这条连接是**直连**的。

试过的补救与结论：

| 方案 | 结果 |
|---|---|
| `NODE_OPTIONS=--require node-proxy.cjs` | ❌ Electron 主进程只放行 `NODE_OPTIONS` 白名单，`--require` 被剔除，子进程也继承不到（`--require` 在 `ELECTRON_RUN_AS_NODE` 手动模式下有效，但 DSH 不是这么起的） |
| 修改 `cordis.patch.yml` 加插件 | 理论可行（DSH 的插件层），需要写一个 cordis 插件并 `pnpm install`，属于改应用生态的做法 |
| `native\` 的 Winsock DLL | ✅ 能覆盖，但需要自带编译器，且对用户态 socket 做全局改道，风险与维护成本都更高 |

**这条通道要不要代理，取决于你的目的**：

- 只是想让**模型调用**（Gemini / OpenAI 兼容接口）走代理 → 现在已经满足，ws 直连 DeepSeek 的 CN 端点通常反而更快更稳；
- 想要**零直连**（例如担心 IP 一致性） → 就需要 `native\`，或改 DSH 插件层。

自检里 `ws/http 通道: 补丁未加载` 就是在如实反映这个边界。

## 7. 已知限制

- **只对“由 `dsh-proxy.cmd` 拉起的这个实例”生效**：从开始菜单直接双击 DSH 不走代理（这也正是“只代理该应用”的代价）。
- **不动系统代理**：所以其他程序、浏览器不受影响。
- **QUIC / HTTP3**：Chromium 走代理时会自动禁用 QUIC，回落到 TCP，属于预期行为。
- **原生 addon**：若某个 .node 原生模块自己调 Winsock、且不看环境变量，脚本方案覆盖不到 —— 这种情况才需要 `native\` 的 DLL 钩子。
- **ws 会话中继直连**：见第 6 节，模型调用不受影响。
- **DSH 升级**：脚本方案与版本无关；如果哪天 DSH 换了运行时策略（例如关掉 Node 的环境变量代理支持），重新跑一次 `-DryRun` 自检即可。

## 8. `native\` —— 可选的 DLL Hook 版（实验性）

`native\` 里是按 `agy_proxy` 思路写的 DLL 版：Hook `connect` / `WSAConnect` / `getaddrinfo` /
`GetAddrInfoW` / `GetAddrInfoExW` / `CreateProcessW`，用 FakeIP（198.18.0.0/15）保留域名、在
Winsock 层直接改道到 SOCKS5/HTTP 上游，并注入子进程。适合“脚本方案覆盖不到的流量”。

状态与前置条件：

- **未在本机编译验证**：这台机器没有 MSVC / MinGW，GitHub 直连 ~48KB/s，264MB 的便携工具链下不动。
- 需要 VS Build Tools（含 C++ 工作负载）或 MinGW-w64（g++ ≥ 9）；
- 编译产物需要放在启动器同目录，并由启动器注入（见 `native\README.md`）；
- 若你确认要这条路线，我可以装工具链把它编译通过、补齐 `build.ps1` 与注入启动器，再做端到端验证。

## 9. 参考

- `agy_proxy`：Antigravity 的免 TUN 代理补丁，DLL 侧载 + Winsock Hook 的完整实现（本项目 `native\` 的思路来源）。
- Node 官方文档：`NODE_USE_ENV_PROXY` / `--use-env-proxy`（Node 24 起对 `fetch`、`http(s)` 生效）。
- Chromium：`--proxy-server` / `--proxy-bypass-list`。
- SOCKS5：RFC 1928；用户名密码认证：RFC 1929。

## 10. 许可

本项目采用 [MIT License](LICENSE)。

`native\third_party\` 下的第三方组件保留各自许可：

| 组件 | 许可 | 用途 |
|---|---|---|
| [MinHook](https://github.com/TsudaKageyu/minhook) | BSD-2-Clause | API Hooking |
| [nlohmann/json](https://github.com/nlohmann/json) | MIT | 配置解析 |

> 与 DeepSeek、Antigravity 均无隶属关系；本项目只操作本机进程的代理配置，不修改任何应用文件。

