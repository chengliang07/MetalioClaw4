# Project Notes

## UI layout rules（新页面必须遵守，踩过坑）

屏幕 720×720。坐标一律用**绝对屏幕坐标**，别在带偏移的容器里用绝对坐标——`detail_page` 这类容器可能有 y=92 偏移，`y=560` 实际落到底边甚至出屏（数学丢踩过）。

- **安全边距**：左右各 ≥ 24px，底部 ≥ 24px；内容区可用范围 x∈[24,696]、y∈[88,696]。
- **顶部栏**：返回键 (20,18,64,64)；标题左对齐 x=100、y=34（与返回键垂直居中对齐），不要用 TOP_MID 居中而让两者错位；右上动作按钮 (596,24,104,52)。
- **底部按钮行**：y=556、高度 84，行内按钮之间留 ≥ 12px 间隙；同一时刻最多 3 个按钮，宽度按 `(616 - 间距)/个数` 分配，不允许重叠。
- **按钮排布必须按状态重排**：同一位置上不同阶段显示不同按钮时（如录音预览态），要在状态切换函数里显式 `lv_obj_set_pos/set_size` 重新摆放，不能靠隐藏来"腾位置"——否则可见按钮会压在一起。
- **字号档位只有 14/16/20/30**（`font_puhui_*`），正文用 20，标题用 30；不要用 22/24/26 这种不存在的字号。
- **点击目标**：主操作按钮高度 ≥ 64px；列表行整行可点（不要只让图标可点）；勾选框视觉 40px 即可，靠整行扩大命中区域。
- **弹窗**：卡片宽 520–560、圆角 28–30、实底 `0x1B2439`；按钮 200×64、圆角 32 胶囊；遮罩用透明或 60% 黑，不要糊满整屏不透明。
- **列表**：卡片宽度 616、左右各留 52px；行高 88–92；行间距 12；文字 20 号、单行省略（DOTS）。
- **颜色**：背景 `0x0B1020`，卡片 `0x16203A`，主色 `0x60A5FA`，警示/录音 `0xDC2626`，完成 `0x34D399`，次要文字 `0x94A3B8`。
- **图片**：`.spng` 自定义解码**不支持** `lv_image_set_scale/rotation`，设了就变空白，只能按原始尺寸显示。
- **验收**：新页面必须自检"最底部元素底边 ≤ 696""任意两个可见按钮矩形不相交"，并在报告里说明这两项。

## ESP32-P4 local flashing

- Preferred local flash command uses the verified venv Python (see "Verified local build" below); `uvx esptool` still works. Do not invent other Python paths.
- Daily flashing writes **only the app partition at 0x400000**:
  `& 'C:\Users\shuocheng\.local\bin\uvx.exe' esptool --chip esp32p4 --port COM12 --baud 921600 write_flash 0x400000 build/xiaozhi.bin`
- A merged image at `0x0` is **factory/recovery only and erases NVS** (WiFi credentials and all settings); never use it for daily flashing. See "烧录方式" below.
- `C:\Users\shuocheng\.local\bin\esptool.exe` is a broken uv trampoline and must not be used.

## Firmware build policy

- **烧录只能由主窗口执行（硬规则）**：`feat/*` 模块窗口没有烧录权限，禁止运行
  `scripts/flash-all.ps1`、`scripts/flash-device.ps1`、`esptool` 或任何打开 COM 口的命令，
  也不得擅自把模块分支合并进 `main`。模块窗口只负责：提交 → push → 用 `scripts/build.ps1` 验证编译，
  然后请主窗口汇总烧录。（2026-11-30 因模块窗口自行烧录被明确纠正）
- **烧录前必须先汇总所有模块分支（固定动作，不许只烧自己的改动）**：
  1. 先把本窗口的改动**提交**（工作区有未提交文件时 git 会拒绝合并，且不会有任何提示）
  2. 逐个检查 `english / oral / pet / podcast`：`git -C ../wt-<m> log --oneline main..HEAD`
  3. 有已提交内容的就 `git merge --no-ff feat/<m>`；有冲突先解决再继续
  4. **合并后必须验证**：`git merge-base --is-ancestor <被合并的提交> HEAD`，并确认输出里有 `Merge made by`
  5. 只合并**已提交**的内容；分支里还在改（未提交）的部分等它提交后再带
  6. 编译烧录后，在报告里列出本次带进来的各分支提交，让用户知道设备上有什么
  7. **编译完成后、烧录之前再扫一次分支**：模块窗口可能正好在这 1~2 分钟里提交。
     若发现新提交，重新合并并重编，不要直接烧（2026-11-27 已因此烧早一次，
     导致口语窗口的新诊断代码不在设备上）。
- Before starting a GitHub Actions firmware build or flashing, report the intended changes and ask the user for confirmation.
- Do not trigger a full firmware build for every small change; batch related fixes before building.

## Verified local build (2026-11-23, Windows)

- Use the venv Python by absolute path; `python` on PATH may not exist:
  `D:\Espressif\tools\python\v5.5.6\venv\Scripts\python.exe`
- Required environment (all of them; missing any one breaks the build):
  - `IDF_PATH=D:\esp\v5.5.6\esp-idf`
  - `IDF_TOOLS_PATH=D:\Espressif`
  - `IDF_PYTHON_ENV_PATH=D:\Espressif\tools\python\v5.5.6\venv`
  - `ESP_IDF_VERSION=5.5`  (must NOT be 5.5.6)
  - `ESP_ROM_ELF_DIR=D:\Espressif\tools\esp-rom-elfs\20260528\`
  - `IDF_PYTHON_CHECK_CONSTRAINTS=0`
  - `PYTHONUTF8=1`, `PYTHONIOENCODING=utf-8`
- Build command must include the response-file flag (Windows command line limit):
  `idf.py -DCMAKE_NINJA_FORCE_RESPONSE_FILE=ON build`
- Tool versions: cmake 3.30.2, ninja 1.12.1, riscv/xtensa-esp-elf 14.2.0_20260121,
  ccache at `D:\Espressif\tools\ccache\4.12.1\ccache-4.12.1-windows-x86_64`.

## Release rules

- **配置来源：只提交 `sdkconfig.defaults`，不提交 `sdkconfig`。**
  - `sdkconfig` 由 IDF 在每个工作区本地生成，已在 `.gitignore` 中；IDF 版本漂移
    （如 `IDF_INIT_VERSION`）因此不会进仓库，也不会造成分支合并冲突。
  - 任何有意的配置调整（内存开关、TCP 缓冲、LVGL 色深、分区表、唤醒词等）
    必须写进 `sdkconfig.defaults`，否则 CI 出的包和本地测的固件不一致。
  - **改配置时只手工改 `sdkconfig.defaults` 里对应的那几行，不要整份重写。**
    尤其不要在自己的 worktree 里跑 `idf.py save-defconfig` 再提交整份文件 ——
    该文件是每行一个符号，整份重写会让每个分支都产生 add/add 冲突，
    合并时只能人工逐行比对（2026-11-27 已因此冲突一次）。
  - 首次创建 defaults（仓库里还没有时）才用 `idf.py save-defconfig` 生成，
    生成后人工检查并入库；之后一律增量修改。
  - 若仍遇到 `sdkconfig.defaults` 冲突：它只是配置文件，直接取"想要的值"即可，
    不要保留冲突标记，改完 `git add` 再继续合并。
  - 新工作区或 CI 首次构建会自动按 defaults 生成 sdkconfig，无需手工拷贝。
- `ota_1` overflow warning (`Part 'ota_1' ... overflow`) is expected: partition layout
  `partitions/v1/32m_dual.csv` reserves ota_1 for another purpose.
- 合并镜像（`esptool merge_bin` 的产物）**只用于产线/救砖**，日常烧录不要用：
  整包从 0x0 写入会把 NVS 区域填成 0xFF，抹掉 WiFi 密码与全部设置。
  日常按分区写入，见文末“烧录方式”。

## Known traps

- Opening COM12 triggers one `CHIP_USB_UART_RESET`; boot log gets truncated at
  re-enumeration. That is a capture artifact, not a firmware reboot loop.
- `Board::GetNetwork()` can return null on the ML307 board; any `network->CreateHttp()`
  without a null guard crashes with Guru Meditation and a reboot loop. Guards exist in
  `ota.cc`, `mcp_server.cc`, `protocols/websocket_protocol.cc`, `protocols/mqtt_protocol.cc`, `assets.cc`.
- `esp-sr` `movemodel.py` crashes under GBK console; `PYTHONUTF8=1` is required.
- Do not change the default boot network to 4G without hardware verification; it has
  caused reboot loops before. WiFi remains the default.
- Device credentials (`device_token`, `api_base`) live in NVS, never in source.

## 烧录方式（必须遵守，否则会抹掉 WiFi 密码）

- 分区表里 > nvsfactory 在 0xA000（200K），nvs 紧随其后到 0x10E000。
- **禁止用 merge_bin 生成的整包从 0x0 写入**：合并镜像会把空档填 0xFF，
  正好覆盖 NVS 区域，导致每次烧录后都要重新配 WiFi、丢失所有设置。
- 只改代码时只写 app 分区：
  esptool --chip esp32p4 -p COM12 -b 460800 write_flash 0x400000 build/xiaozhi.bin
- 改了模型/资源时再追加对应偏移，但**永远不要写 0x0 的整包**。
- 只有分区表或 bootloader 变更时才写 0x2000 / 0x9000。

## 烧录一律用 scripts/flash-all.ps1

- 该脚本强制执行固定动作：扫描四个分支 → 合并 → **校验每个分支 HEAD 都是 main 祖先**
  → 编译 → 只写 app（资源/模型变更时追加）→ 推送。
- 只能在主仓库（`E:\09-Soft_DEV\metalio-claw4`）的 `main` 分支运行；模块 worktree/`feat/*` 会被拒绝。
- `scripts/flash-device.ps1` 只是主窗口的薄封装：抢锁后转调 `scripts/flash-all.ps1`（默认 app-only，不再写 `@flash_args` 全部分区）。
- `scripts/parallel/flash.ps1` 的 `-Mode merged`（0x0 整包）仅产线/救砖可用，必须显式加 `-AllowEraseNvs`；否则直接拒绝。
- 校验不通过会直接拒绝烧录，避免"只烧自己的改动"。
- 2026-11-30 教训：调试闹钟期间为图快连续几轮"改完立即烧"，漏掉 oral 2 个、
  pet 3 个提交，设备上跑的不是最新代码。
