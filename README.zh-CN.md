<h1 align="center">BotFlow</h1>

<p align="center">
  <strong>本地优先、跨平台的 AI 智能体编排与远程协作平台——纯 C11 核心运行时，覆盖 3 种形态与 6 大操作系统。</strong>
</p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-Apache--2.0-111111?style=for-the-badge" alt="Apache-2.0 许可证"></a>
  <a href="https://github.com/dm-mdz/botflow/actions/workflows/ci.yml"><img src="https://github.com/dm-mdz/botflow/actions/workflows/ci.yml/badge.svg" alt="CI 构建状态"></a>
  <img src="https://img.shields.io/badge/Clients-3%20Form%20Factors%20%C3%97%206%20OS-111111?style=for-the-badge" alt="3 形态 x 6 系统">
  <img src="https://img.shields.io/badge/Core-Pure%20C11%20%2B%20DM-111111?style=for-the-badge" alt="纯 C11 + DM">
</p>

<p align="center">
  <a href="README.md">English</a> ·
  <a href="README.zh-CN.md">简体中文</a> ·
  <a href="#架构总览3-形态--6-系统">架构总览</a> ·
  <a href="#快速上手">快速上手</a> ·
  <a href="#语音输入asr配置与推荐">语音输入（ASR）</a> ·
  <a href="#代码签名政策signpath-foundation">代码签名政策</a>
</p>

<p align="center">
  <img src="oss/assets/hero.png" alt="BotFlow 主视觉" width="100%">
</p>

---

## 核心特性

- **本地优先、零云端中转**：主控宿主机本地运行 `botflow-core`，采用单写者 SQLite WAL 存储与端到端认证传输，零遥测、不依赖外部云端后端。
- **单一协议事实源**：所有 RPC、推送主题与错误码均由 `schema/*.json` 经 `tools/gen_schema.py` 自动生成 C11、TypeScript 与 Dart 绑定代码，杜绝跨端协议漂移。
- **严格安全边界**：专用敏感数据帧标志（`DM_FRAME_F_SENSITIVE = 0x04`）实现保险箱凭据用后立即擦零，配合沙箱隔离与人工审批介入机制。
- **多端实时协同**：在 macOS、Windows、Linux 桌面端编排多智能体项目，并随时通过 iOS、iPadOS、Android 或 HarmonyOS 便携端实时查看进度、语音对话、审批确认与远程接管。

<p align="center">
  <img src="oss/assets/showcase.png" alt="BotFlow 多端协作界面展示" width="100%">
</p>

---

## 架构总览（3 形态 × 6 系统）

- **核心运行时（`botflow-core`，纯 C11 + DM）**：
  - 分层架构：`public/`（DM 运行时及可选 SQLite3 WAL、yyjson、llhttp、Monocypher、mbedTLS 扩展）-> `src/svc/`（进程、推送、同步、密钥与审批门禁、调度器、用量、对象存储、模型目录）-> `src/biz/`（集群、工作区、对话、任务、工具）-> `src/api/`（本地 RPC、ACP 智能体桥接、MCP 服务、HTTP/WS 代理、CLI）。
  - 单一 Schema 契约（`schema/*.json` -> `tools/gen_schema.py`）统一生成 C、TypeScript 与 Dart 协议绑定。
  - 严格隔离敏感凭据通道（`DM_FRAME_F_SENSITIVE = 0x04`）与独立单写 SQLite WAL 线程。
- **3 种形态 × 6 大操作系统**：
  1. **桌面客户端（`clients/desktop/`）**——**macOS、Windows、Linux**：Electron 薄壳（`clients/desktop/shell/`）+ 六端共享 Svelte 5 / TypeScript 前端（`packages/core/`、`packages/ui/`），通过本地认证回环 HTTP/WS 连接 `botflow-core`。
  2. **命令行与无头守护进程（`botflow-cli`、`botflow-core --headless`）**——**macOS、Windows、Linux**：零依赖纯 C11 CLI，提供标准化 `0..9` 退出码，适合自动化与无头服务器部署。
  3. **移动与平板原生薄壳（`clients/mobile_shells/`，统一消费 `packages/core/` 与 `packages/ui/`）**——**Android、iOS、iPadOS、HarmonyOS**：Flutter 便携端（含原生 iPadOS 自适应外壳），通过局域网、系统级 VPN/隧道或直连端点接入用户自持主控节点，不含本地重型执行器与高危租约释放权限。

---

## 快速上手

- **环境依赖**：CMake >= 3.20、Ninja、C11 编译器（Clang / GCC / MSVC）、Python 3.9+；可选 Node.js >= 20 与 pnpm（`clients/desktop/`）、Flutter >= 3.24（`clients/portable/`）、Xcode（macOS/iOS/iPadOS）。

```bash
# 1. 初始化子模块并运行协议与架构门禁
git submodule update --init --recursive
python3 tools/gen_schema.py --check
python3 tools/check_arch.py --all

# 2. 编译并测试 C11 核心与 CLI
cmake -S . -B build -G Ninja
cmake --build build -j
ctest --test-dir build --output-on-failure

# 3. 启动 CLI 或无头核心
./build/botflow-cli --help
./build/botflow-core --headless --http-port 18421 --auth-token-env BOTFLOW_TOKEN
```

---

## 语音输入（ASR）配置与推荐

BotFlow 支持接入任何遵循标准 OpenAI `/v1/audio/transcriptions` multipart 接口的语音转文字服务（支持本机自托管或云端服务）。

- **推荐本地 / 自托管模型**：**`Qwen3-ASR-1.7B`**，部署在任意兼容 OpenAI `/v1/audio/transcriptions` 的 HTTP 服务后即可使用（其他兼容 OpenAI 接口的本地或云端 ASR 服务同样开箱即用）。
- **三步配置**：
  1. 在桌面端或便携端打开 **设置 -> 语音输入（ASR）**。
  2. 填写 **接口地址（Endpoint URL）**（例如 `http://127.0.0.1:8765/v1/audio/transcriptions`）、**模型名称**（`Qwen3-ASR-1.7B`），若接口需要鉴权再选填 **API Key**。
  3. 点击 **测试连接** 验证转写连通性后保存。
- **多端桌面代理架构**：当便携端连接至你的主控桌面主机时，由主控桌面代理将录制的语音音频转发至你配置的 ASR 服务。只需部署一份本地或自托管 ASR 服务，即可为所有已连接的移动与平板设备提供语音输入，无需将 ASR 服务暴露到公网。

---

## 代码签名政策

### 代码签名政策（SignPath Foundation）

- **Windows 官方发布签名**：BotFlow 官方 Windows 发布版二进制文件计划由 [SignPath.io](https://signpath.io/) 提供免费开源代码签名，证书由 [SignPath Foundation](https://signpath.org/) 签发。
- **零证书公网 CI**：公网 GitHub Actions 工作流（`.github/workflows/ci.yml` 与 `.github/workflows/release.yml`）全程零仓库 Secrets、零私钥证书运行，生成确定性构建归档与 `SHA256SUMS.txt` 校验清单并仅写入 Draft Release，经维护者审核后再手动发布。
- **隐私与维护者**：依据 [PRIVACY.md](PRIVACY.md)，BotFlow 坚持本地优先，除非用户主动触发或路由至用户自行配置的端点，否则不向外部服务发送任何用户数据、凭据或遥测信息。官方源码与发布由 **MDZ** 维护于 [https://github.com/dm-mdz/botflow](https://github.com/dm-mdz/botflow)。

---

## 安全、隐私与许可证

- **隐私政策**：本地存储、敏感帧擦零与零遥测承诺详见 [PRIVACY.md](PRIVACY.md)。
- **安全政策**：漏洞报告与安全边界详见 [SECURITY.md](SECURITY.md)。
- **参与贡献**：代码规范与提交流程详见 [CONTRIBUTING.md](CONTRIBUTING.md)。
- **商标声明**：品牌名称与视觉资产使用规则详见 [TRADEMARKS.md](TRADEMARKS.md)。
- **开源许可与致谢**：本项目基于 [Apache License 2.0](LICENSE) 开源；第三方开源组件与归属声明见 [NOTICE](NOTICE)。
