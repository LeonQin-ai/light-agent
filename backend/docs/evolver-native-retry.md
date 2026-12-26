# Agent Evolver 原生读取重试

在 Light Agent 启动环境设置 `LIGHT_AGENT_EVOLVER_RETRY_URL=http://127.0.0.1:8085`，即可让原生文件工具读取本机 Agent Evolver 的活动重试策略。地址使用 `127.0.0.1` 和显式端口。Agent Evolver 需要激活类别为 `tool` 的重试能力。省略环境变量时，文件读取使用默认行为。

原生 `file_read` 先按现有权限检查和参数校验执行。只有从已打开的普通文件读取时出现中断、临时不可用，或 Windows 字节锁冲突，才向 Evolver 查询。请求体仅包含：

```json
{"category":"tool","idempotency_verified":true,"prior_retries":0}
```

客户端只接受 HTTP 200、`retry_allowed: true` 和有效的活动制品 ID。请求使用 350 ms 超时和 511 字节响应上限。获准后，工具沿用已打开的文件句柄和原偏移重读一次。路径、文件内容和会话信息保留在运行时。策略不可用、响应无效、拒绝许可或任务取消时保留原错误。

`GET /v1/trace/history` 中的 `evolver.file_read.retry` span 表示首次原生读取失败并进入获准恢复。其 `status` 值为 `1`（恢复成功）或 `-1`（恢复失败）。每个 span 附有既有的任务 ID 和 span ID，可供采集器去重。该 span 仅记录状态与时间。

增量采集使用 `GET /v1/trace/history/page?version=2`。两个版本共用游标，省略 `version` 时返回原格式。第二版去掉会话标识、命令、参数和输出，只保留允许的事件名称、任务和步骤编号、耗时和结果。未知工具归为 `tool.other`。

`task.run` 的 `tokens_in` 和 `tokens_out` 反映模型报告并由运行时记账的用量。输出包含推理 token。没有用量报告时省略这两个字段。`workflow.step` 的 `step_id` 是节点在输入定义中的序号，从 1 开始。节点内部的规划和工具跨度通过 `parent_id` 指向节点跨度。任务最终成功时，其中的失败工具跨度仍保留。

桌面端「进化记录」通过 Light Agent 自己的 `GET /v1/evolution/overview` 展示当前策略、最近一次变更和每日评估。若只需查看进化进度，在启动 Light Agent 运行时前设置 `LIGHT_AGENT_EVOLVER_STATUS_URL=http://127.0.0.1:8085`。未设置时沿用原生重试地址。桌面端的读取沿用现有 Light Agent API 认证，Evolver 只接收只读查询。只有实际重试成功且任务完成，当前任务或历史记录才会显示文件读取恢复。

Windows 回归使用真实文件字节锁和受控策略响应。编译单元测试后二进制可单独运行此用例。

```powershell
./build.ps1 test
./build/light-agent-test.exe --evolver-native-retry
```

`python tests/test_evolution_overview_e2e.py` 验证桌面只读桥接和历史记录，运行前先构建 Light Agent。
