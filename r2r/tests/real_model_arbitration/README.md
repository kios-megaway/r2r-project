# 真实模型对话仲裁测试

此工具通过真实 Daemon、native Worker 和通用仲裁原语调用部署端模型。业务侧使用 Mock 原语，覆盖 10 个意图、5 个常驻服务、设备授权、检查点恢复、会话结束、契约分页及故障隔离。

凭据由 `--key-file` 读取，文件权限应为 `0600`，放在 Git 忽略的本地目录。观察代理只在进程内追加认证头，写出的请求记录包含合成业务数据和模型响应。每次运行设置调用上限，避免无限调用。

```bash
/usr/bin/python3 \
  tests/real_model_arbitration/run.py \
  --key-file /absolute/local/private.key \
  --endpoint https://provider.example/v1/chat/completions \
  --model provider-model-id \
  --build build-e2e \
  --output /absolute/local/reports/run-01
```

通过 `--endpoint` 指定完整 chat completions 地址，`--model` 指定模型 ID，也可使用 `R2R_TEST_MODEL_ENDPOINT`、`R2R_TEST_MODEL`。`--case 01 --case 03` 选择场景，`--max-calls` 限制整个运行的适配器请求数。运行前构建 `r2r_daemon`、`r2r_native_worker`。

`REPORT.md` 是逐场景报告，`results.json` 是机器可读汇总，`model-NNNN.json` 保存原始请求响应和 token 用量。每个场景目录保存输入时间线、断言、实际任务配置、契约、Daemon 日志、Mock 轨迹和会话记录。故障场景明确标记为 `fault`，不计入模型语义成功率。首轮记录应保留，修复后的结果另建输出目录。

模型调用为一次请求，适配器不自动重试或修复响应。测试的部署策略固定，场景不会注入期待答案。HTTP 503、格式错误、越权意图、缺少参数、非法枚举、截断输出使用明确标注的模拟响应；延迟场景仍调用真实模型，只延迟返回。控制器错误与缺失停止回执由 Mock 注入。

运行测试驱动的 Python 需要可用的 `ssl` 模块；Worker 的嵌入式 Python 通过本地 HTTP 连接观察代理，二者可使用不同的 Python 安装。
