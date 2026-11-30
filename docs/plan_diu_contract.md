# 计划丢 · 设备端联调契约（v0.1 草案）

> 用途：Web/后台与设备端（MetalioClaw4 固件）对齐「计划丢」接口。**设备端实现为事实标准**，后台按本契约供数。
> 日期：2026-11-30 ｜ 状态：待双方确认后冻结

---

## 0. 分工与本期范围

- **设备端**：口述计划录音 → 上传 → 展示 AI 拆出的待办列表；勾选完成、删除、对某条语音改写；日/周切换。
- **后台（本期只做只读）**：
  - 提供设备侧 4 个接口（列表 / 口述上传拆解 / 勾选 / 删除 / 改写）。
  - 给老师/家长一个**只读展示页**：按学生 + 日期看他的计划，以及每条**是否已勾选完成**。
  - **本期不做**：编辑计划文本、给学生的回复/点评、任务推送、提醒。后台只查看。

---

## 1. 通用约定

- `api_base` = `https://www.yi-edu.com`（带 www）。
- 鉴权：`Authorization: Bearer <device_token>`，与英语/播客/数学同一设备令牌；服务端 `sha256(token) → student_devices(status=active) → student_id`。**固件不存 student_id**。
- 编码：JSON 接口 `application/json`；上传接口 `Content-Type: audio/wav`。
- 时间：`date` 为 `YYYY-MM-DD`，时区 `Asia/Shanghai`。
- `id`：后台 `plan_tasks.id`（uuid），设备原样回传（路径参数做 URL 编码）。
- `period`：`day`（今日）或 `week`（本周）。

---

## 2. 数据模型语义

- 一条记录 = 一个待办（`text` 为一句短计划，建议 ≤ 30 字）。
- 学生一次口述 = 一次 ingest；后台用 ASR + LLM 拆成 1..N 条待办写入 `plan_tasks`。
- `done` 表示学生是否勾选完成；`done_at` 记录勾选时间（只读展示用）。
- 改写（语音修改）只改该条 `text`，不改 `id`。

---

## 3. 接口

### 3.1 拉取列表
`GET {api_base}/api/device/v1/plan/tasks?period=day|week&date=YYYY-MM-DD`

响应：
```json
{
  "tasks": [
    { "id": "uuid", "text": "背 20 个单词", "done": true,  "date": "2026-11-30", "period": "day" },
    { "id": "uuid", "text": "数学错题重做 3 道", "done": false, "date": "2026-11-30", "period": "day" }
  ]
}
```
- `period=week` 时返回该自然周（周一–周日）范围的任务。
- 排序建议：未完成在前，其次按创建时间升序。

### 3.2 口述计划上传（AI 拆解）
`POST {api_base}/api/device/v1/plan/ingest`
- Header：`Authorization`，`Content-Type: audio/wav`
- Body：**原始 WAV 字节**（16kHz / 单声道 / PCM16，≤ 60s）
- 成功响应（HTTP 200）：
```json
{
  "tasks": [
    { "id": "uuid", "text": "背 20 个单词", "done": false, "date": "2026-11-30", "period": "day" }
  ]
}
```
- **必须返回该 period + date 下的完整列表**（设备会用响应整体替换本地列表）。
- 拆解失败时返回 `{"tasks":[]}`，设备提示「没听清，再说一次计划」。

### 3.3 勾选完成
`POST {api_base}/api/device/v1/plan/tasks/{id}/check`
```json
{ "done": true }
```
响应：HTTP 200，body 可为 `{"ok":true}` 或更新后的 task。设备采用乐观更新，失败时会重新拉列表。

### 3.4 删除
`DELETE {api_base}/api/device/v1/plan/tasks/{id}`
响应：HTTP 200，body 可为 `{"ok":true}`。

### 3.5 语音改写某一条
`POST {api_base}/api/device/v1/plan/tasks/{id}/edit`
- Header：`Content-Type: audio/wav`
- Body：原始 WAV（同上参数）
- 响应：
```json
{ "task": { "id": "uuid", "text": "背 30 个单词", "done": false, "date": "2026-11-30", "period": "day" } }
```

### 3.6 错误码
| HTTP | body | 场景 | 设备展示 |
|---|---|---|---|
| 400 | `{"error":"invalid_audio"}` | WAV 无法解析/超限 | 录音格式不支持，再讲一次 |
| 401 | `{"error":"device_unauthorized"}` | 令牌无效 | 设备未授权，请联系老师 |
| 404 | `{"error":"task_not_found"}` | 任务不存在 | 已删除这条（并刷新） |

---

## 4. 后台只读展示页（本期交付物）

给老师/家长的页面，**只有一个能力：看**。

- 入口：学生详情 / 成长档案里的「计划丢」页签。
- 顶部：日期选择（默认今天）+ 今日/本周切换。
- 列表列：`text`、`done`（勾选状态，只读）、`done_at`（完成时间）、来源（语音）。
- 每行可见状态：已完成 ✓ / 未完成 ○；本周视图按日期分组。
- 汇总：今日完成 x/y、本周完成 x/y。
- 不放任何按钮：不能改文本、不能增删、不能回复、不能推送。

---

## 5. 边界与限制

- 录音：WAV / 16kHz / 单声道 / PCM16，单次 ≤ **60s**，≤ 10MB。
- 一次口述拆出条数建议 ≤ 8 条，超出截断并在响应里按前 8 条返回。
- 每设备并发：同一学生同时只上报一次 ingest（设备端串行，无需后台加锁）。
- 音频建议存 Supabase 私有桶 `plan-voice`（`student_id/date/uuid.wav`），本期后台页面不必播放。

---

## 6. 待后台确认

1. `period=week` 是否按自然周（周一–周日）返回？跨周补录如何处理？
2. ingest 返回的 `tasks` 是否包含**历史已存在**的条目（设备会整体替换列表）——建议是。
3. 是否保留每次口述的原始音频与 ASR 文本？（只读页不展示，但便于追溯）
4. 勾选/删除是否需要 `done_at`、`deleted_at` 软删除？只读页需要 `done_at` 展示完成时间。
5. 学生跨天未完成的计划是否顺延到次日？（设备端不做顺延，随机显示当天/当周数据）

---

## 7. 版本

- v0.1（2026-11-30）：初版，设备端已实现，待后台确认 §6 后冻结。
