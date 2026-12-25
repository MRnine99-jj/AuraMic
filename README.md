# AuraMic 灵声（Aemeath Edition v2.2.0）

纯原生 **C11** 编写的超轻量 Windows 离线 GPU 悬浮语音输入工具（单文件可执行程序约 **316 KB**），基于 **WASAPI 按需采集 + sherpa-onnx（Fun-ASR-Nano / SenseVoice）+ Silero VAD v5**，平时待命 **0% 麦克风与降噪占用**，支持全局快捷键唤醒、桌面液态玻璃悬浮窗、一键场景模式切换与 **鸣潮「爱弥斯」双暗色主题**。

<p align="center">
  <img src="docs/preview_starlight.png" width="48%" alt="星辉夜樱主题" />
  <img src="docs/preview_mecha.png" width="48%" alt="隧者兵装主题" />
</p>

## 核心特性

- **极简原生架构**：纯 C11 编译为 ~316 KB `AuraMic.exe`，无 Electron / WebView 运行时负担；设置面板通过仅监听 `127.0.0.1` + 随机令牌鉴权的本地微服务器与系统 Edge `--app` 模式呈现，关闭即释放。
- **按需 WASAPI 采集**：平时待命完全关闭麦克风通道（0% 音频线程与 Broadcast GPU 占用），仅在按下快捷键或点击悬浮窗说话时打开通道，说完立即释放。
- **离线双引擎 ASR（CUDA / CPU）**：
  - `Fun-ASR-Nano`：高精度、抗口音、支持中英混说与自定义热词。
  - `SenseVoice`：极速低显存占用，适合游戏/重负载或纯 CPU 兜底。
  - 内置 `Silero VAD v5` 自动停顿分段，支持简体中文强制转换与智能标点/数字（ITN）。
- **4 套一键场景模式**（右键悬浮窗/托盘或设置面板 2×2 卡片一键切换）：
  | 场景模式 | 适用情境 | 自动匹配麦克风 | 引擎 / 设备 | VAD / 分段 |
  | :--- | :--- | :--- | :--- | :--- |
  | **音乐专注** | 外放音乐/白噪音环境 | `NVIDIA Broadcast`（未安装自动回退系统默认） | Fun-ASR-Nano · CUDA | `0.55` / `1000ms` / `15s` |
  | **日常安静** | 安静桌面日常对话 | 系统默认麦克风 | Fun-ASR-Nano · CUDA | `0.42` / `950ms` / `15s` |
  | **极速低占** | 游戏或高负载场景 | 系统默认麦克风 | SenseVoice · CUDA | `0.45` / `750ms` / `12s` |
  | **零显卡模式** | 完全释放独立显卡 | 系统默认麦克风 | SenseVoice · CPU | `0.45` / `850ms` / `12s` |
  - 在「音乐专注」与「日常安静」间互切可复用已加载的 `Fun-ASR-Nano` 实例，秒切不重载模型。
  - 支持开启「切到『音乐专注』自动静默拉起 NVIDIA Broadcast」（`--process-start-args --launch-hidden`），无需让 Broadcast 开机常驻后台。
- **爱弥斯（Aemeath）双暗色主题**：
  - **星辉夜樱**：黑曜梅紫底 + 樱粉星辉高光 + 香槟金标题渐变。
  - **隧者兵装**：碳黑钛金底 + 热熔琥珀金高光 + 暖金绯红渐变。
  - 设置面板右上角与托盘/悬浮窗右键菜单均可一键切换，桌面悬浮窗实时同步配色。
- **全局热键与无感上屏**：默认 `F8`（支持自由录制组合键与鼠标侧键），支持「切换说话 / 按住说话」双模式，支持剪贴板粘贴（自动恢复原剪贴板）或 Unicode 逐字输入。

## 目录结构与运行依赖

本仓库仅包含源码、图标与构建脚本，不包含体积较大的 CUDA 动态库与离线模型权重。运行编译产物 `dist/AuraMic.exe` 前，请在 `dist/` 同级放置（或通过环境变量 `AURAMIC_RUNTIME_DIR` 指向）以下目录：

```text
AuraMic/
├── AuraMic.exe
├── panel.html
├── auramic.ico / auramic-aemeath.ico / auramic-icon-256.png
├── libs/
│   ├── sherpa-onnx-c-api.dll       # 来自 k2-fsa/sherpa-onnx Releases (win-x64 CUDA 或 CPU 版)
│   └── onnxruntime*.dll / ...      # 同包附带的 ONNX Runtime 与 CUDA 依赖 DLL
└── models/
    ├── silero_vad.onnx
    ├── funasr-nano/                # encoder_adaptor.int8.onnx / llm.int8.onnx / embedding.int8.onnx / tokenizer
    └── sense-voice/                # model.int8.onnx / tokens.txt (可选，用于极速低占/零显卡模式)
```

> 运行时与模型权重请从官方上游下载：[k2-fsa/sherpa-onnx Releases](https://github.com/k2-fsa/sherpa-onnx/releases)。

## 从源码编译

环境要求：Windows x64 + [Zig](https://ziglang.org/download/)（推荐 0.13+，本机使用 Zig 0.17.1 编译验证通过）。

```powershell
# 若 zig 已加入 PATH：
.\scripts\build.ps1

# 或手动指定 zig.exe 路径：
.\scripts\build.ps1 -ZigPath "C:\path\to\zig.exe"
```

编译成功后产物输出至 `dist/`：`AuraMic.exe`、`panel.html` 及图标文件。

## 致谢与许可

- 语音推理引擎：[sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx) · [Fun-ASR](https://github.com/FunAudioLLM/FunASR) · [SenseVoice](https://github.com/FunAudioLLM/SenseVoice) · [Silero VAD](https://github.com/snakers4/silero-vad)
- 主题灵感：《鸣潮》爱弥斯（Aemeath）同人暗色配色（非官方衍生美术，角色版权归原著作权方所有）。
- 本项目源码基于 [MIT License](LICENSE) 开源。
