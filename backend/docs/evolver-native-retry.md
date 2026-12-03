# Agent Evolver 原生读取重试

在 Light Agent 启动环境设置 `LIGHT_AGENT_EVOLVER_RETRY_URL=http://127.0.0.1:8085`，即可让原生文件工具读取本机 Agent Evolver 的活动重试策略。地址使用 `127.0.0.1` 和显式端口。Agent Evolver 需要激活类别为 `tool` 的重试能力。省略环境变量时，文件读取使用默认行为。

原生 `file_read` 先按现有权限检查和参数校验执行。只有从已打开的普通文件读取时出现中断、临时不可用，或 Windows 字节锁冲突，才向 Evolver 查询。请求体仅包含：

```json
{"category":"tool","idempotency_verified":true,"prior_retries":0}
```

客户端只接受 HTTP 200、`retry_allowed: true` 和有效的活动制品 ID。请求使用 350 ms 超时和 511 字节响应上限。获准后，工具沿用已打开的文件句柄和原偏移重读一次。路径、文件内容和会话信息保留在运行时。策略不可用、响应无效、拒绝许可或任务取消时保留原错误。

`GET /v1/trace/history` 中的 `evolver.file_read.retry` span 表示首次原生读取失败并进入获准恢复。其 `status` 值为 `1`（恢复成功）或 `-1`（恢复失败）。每个 span 附有既有的任务 ID 和 span ID，可供采集器去重。该 span 仅记录状态与时间。

Windows 回归使用真实文件字节锁和受控策略响应。编译单元测试后二进制可单独运行此用例。

```powershell
./build.ps1 test
./build/light-agent-test.exe --evolver-native-retry
```
