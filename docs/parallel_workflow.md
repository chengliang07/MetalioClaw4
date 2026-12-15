# 多窗口并行协作约定（metalio-claw4）

> 目的：多个对话窗口同时改不同模块，**每次构建都包含全部最新改动**，**烧录不打架**，**互不覆盖**。
> 约束来源：ESP-IDF 的 `build/` 目录不是多进程安全的；整机只有一个烧录口 COM12。

## 一、核心结论（先看这个）

| 你的需求 | 对应机制 |
|---|---|
| 每次构建包含所有最新改动 | **单一工作区**（不建 worktree），所有窗口改同一棵树 |
| 互不覆盖 | **模块认领表** `docs/parallel/claims.json` + `check_scope.ps1` 自检 |
| 构建不打架 | **构建闸门** `scripts/parallel/build.ps1`（文件锁，串行化） |
| 烧录不打架 | **烧录闸门** `scripts/parallel/flash.ps1`（文件锁 + 端口重试） |
| 最后合并打包 | 集成窗口/主窗口执行 `merge → 全量构建 → 烧录 app 分区（0x400000）→ tag`；`merge_bin` 仅用于产线/救砖 |

**不要用 worktree 做日常并行**：worktree 之间必须 merge 才算"含全部改动"，中间态会出现"我这能编、你那编不过"，正好和你的第 1 条需求相反。
只有一种情况用 worktree：需要对两个完整版本做 A/B 对比验证，或做高风险重构隔离。那时各自 `idf.py -B build-xxx`，最后合并。

## 二、三条铁律

1. **一个窗口只改自己认领的路径**。要跨模块，先在 claims.json 里加路径并通知相关窗口，再改。
2. **构建只能走 `scripts/parallel/build.ps1`**，禁止直接 `idf.py build`。锁保证同一时刻只有一个 ninja；否则就是今晚的 `PermissionError: CMakeCache.txt` / `resources.bin 被占用`。
3. **烧录只能由主窗口/集成窗口执行**（脚本：主窗口 `scripts/flash-all.ps1`，或 `scripts/parallel/flash.ps1`），并且**默认只写 app 分区（0x400000）**。其他窗口想验证，把固件路径给主窗口，由它统一烧。串口只有一个，并发烧必有一方失败。
   **日常禁止写 0x0 整包**：整包会填掉 NVS（WiFi 密码与全部设置），仅产线/救砖时使用，且 `flash.ps1 -Mode merged` 必须显式加 `-AllowEraseNvs`。

## 三、每个窗口第一条消息的模板（复制粘贴）

```
[模块] oral
[允许改动] main/display/screen/oral_screen/**, docs/oral_relay_contract.md
[只读] main/audio/**, main/application.cc
[构建] scripts/parallel/build.ps1 -Owner oral
[烧录] 无权限（集成窗口统一烧）
[并行中的其他窗口] podcast / audio / ui
[任务] 修 jitter buffer …
```

模块窗口的自我约束：

- 构建前先 `scripts/parallel/check_scope.ps1 -Owner oral`，越界就停下来问，不要硬改。
- 构建失败先看是不是别人的模块编译错误（日志里的路径），是的话不要修别人的文件，报告给对应窗口。
- 改完只 commit 自己的路径：`git add main/display/screen/oral_screen && git commit -m "fix(oral): ..."`。
- **不碰** `sdkconfig`、`CMakeLists.txt`、`partitions/`、`main/idf_component.yml`（这些归集成窗口）。

## 四、集成窗口第一条消息的模板

```
[模块] integration
[允许改动] CMakeLists.txt, main/CMakeLists.txt, sdkconfig.defaults, partitions/**, scripts/**, docs/**
[任务] 收口：合并 oral/podcast/audio 三个分支 → 全量构建 → 烧录 app（0x400000）→ 打 tag
[顺序] 1 合并 2 冲突处理 3 构建 4 烧录 app 5 冒烟 6 tag 7 仅产线/救砖时 merge_bin
```

集成窗口职责：

1. `git merge --no-ff` 各模块分支，冲突只由集成窗口裁决。
2. `scripts/parallel/build.ps1 -Owner integration -Mode fullclean`（全量，避免增量漏编）。
3. **日常烧录只写 app 分区（0x400000）**：主窗口执行 `scripts/flash-all.ps1`（扫描四个分支 → 合并 → 编译 → 只写 app，模型/资源变更时追加对应分区），或 `scripts/parallel/flash.ps1 -Owner integration`（默认 `-Mode app`，只写 `0x400000 xiaozhi.bin`；改了模型/资源/分区表时才用 `-Mode all` 按 `build/flash_args` 写分区）。两种方式都不碰 0x0/NVS。
4. 冒烟：串口看 `app_init App version` + 打开口语页一轮对话。
5. `git tag -a v<ver>`。
6. **仅产线/救砖**才生成并写 0x0 整包：`python scripts/release.py` 生成合并镜像（`build/merged-binary.bin`，打包在 `releases/`），再 `scripts/parallel/flash.ps1 -Owner integration -Mode merged -Image <整包> -AllowEraseNvs`。**0x0 整包会抹掉 NVS（WiFi 密码与全部设置）**，日常禁止使用。

## 五、`sdkconfig` 的处理

- **只提交 `sdkconfig.defaults`**；`sdkconfig` 已被 `.gitignore` 忽略，由每个 worktree 本地生成，不会进 diff/merge（不要再对它用 `skip-worktree`）。
- 有意的配置调整必须写进 `sdkconfig.defaults`，不要只改本地 `sdkconfig`：否则本地测的固件和 CI/发布包不一致。
- `scripts/build.ps1` 会在构建前对比本地 `sdkconfig` 与 `sdkconfig.defaults` 的配置项并给出醒目警告（**不会自动覆盖本地文件**）。看到警告先判断是有意本地试探，还是漏改 defaults。

## 六、典型并行节奏

```
窗口 A (oral)      ──改──> build.ps1 ──> commit ──┐
窗口 B (podcast)   ──改──> build.ps1 ──> commit ──┼──> 集成窗口: merge → full build → 打包 → 烧录 → tag
窗口 C (audio)     ──改──> build.ps1 ──> commit ──┘
```

- 三个窗口的 `build.ps1` 会排队，不会互相踩；每次构建看到的都是三个人当前的磁盘状态（满足"含全部最新改动"）。
- 如果有人正改到一半（编译不过），别人的构建也会失败——这是单工作区的代价。缓解：**小步提交 + 改完立刻构建**，失败就在自己窗口修好再放手。
- 需要"我这半成品不干扰别人"时，用分支：`git switch -c feat/oral-xxx`，改完再切回并合并。切分支前必须 `git stash` 自己的半成品，**且只在没有任何构建在跑时切**（`build.ps1` 会在锁里拒绝并发）。

## 七、成本参考

| 项 | 数值 |
|---|---|
| 单个 `build/` 体积 | ≈0.8 GB |
| 增量构建（改 1 个 cc） | 40–90 s |
| 全量构建 | 12–20 min |
| 烧录 | 25–40 s |
| 一次构建锁的等待 | 通常 <2 min（三个人轮流） |

## 八、工具清单

| 脚本 | 作用 |
|---|---|
| `scripts/parallel/build.ps1` | 串行构建，带锁、日志、错误摘要；`-DryRun` 只验锁与环境 |
| `scripts/parallel/flash.ps1` | 串行烧录，带锁、端口重试、hash 校验；默认 `-Mode app` 只写 `0x400000`；`-Mode all` 才按 `build/flash_args` 写多分区；`-Mode merged` 仅产线/救砖且必须 `-AllowEraseNvs` |
| `scripts/parallel/check_scope.ps1` | 校验本次改动是否超出认领范围 |
| `docs/parallel/claims.json` | 模块 → 路径 认领表 |

锁与日志落在仓库根的 `.gates/`（已 gitignore），**不要**放 `build/`：
部分权限环境（含 DSH 沙箱）对 `build/` 不可写，会导致闸门自身拿不到锁。

`.ps1` 脚本：**无 BOM 的必须纯 ASCII**。Windows PowerShell 5.1 会把无 BOM 的 UTF-8
当 ANSI 解析，中文注释会把下一行吃掉（已踩过：`flash-all.ps1` 的 `$baud_plan` 被算成 576000）。
含中文的脚本必须保存为 UTF-8 with BOM。

已验证的闸门行为：

| 场景 | 结果 |
|---|---|
| 正常取得锁 | `build lock acquired` → 构建 → 释放，不留锁目录 |
| 锁被占用 | 排队等待，超时按 `-LockTimeoutSec` 退出码 3 |
| 崩溃残留锁（>6h） | 自动接管，无需手删 |
| `-DryRun` | 打印 gcc 路径与 IDF 版本，不构建 |
| `flash.ps1 -Mode merged` 缺 `-AllowEraseNvs` | 退出码 2，提示会抹 NVS |
| `flash.ps1 -Mode merged -AllowEraseNvs` 缺 `-Image` | 退出码 2 |
