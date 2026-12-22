# 安全说明

[English](SECURITY.en.md) · [简体中文](SECURITY.md)

## 部署凭据

集群部署时生成独立的密钥和访问凭据，替换示例配置中的占位值。私钥、令牌和实际设备网络设置保存在 `.local/` 或仓库外，使用适当的文件权限。

本地 API、调试、资源监控和抓包都可能涉及设备状态或业务数据。部署时根据[安全与分组](docs/developer-guide/system/security-and-grouping.md)及[接口说明](r2r/docs/developer/api.md)配置接入控制，不将开发端口直接暴露到不受信任的网络。

## 公开内容检查

提交前运行 `python3 scripts/check_public_workspace.py`，暂存后运行 `python3 scripts/check_public_workspace.py --staged`，并人工检查差异。自动检查覆盖常见私钥、令牌、账户路径和目录边界。

发现已公开的密码、令牌或私钥时，立即撤销或轮换凭据，更新部署配置，并按泄露范围清理相关记录。

## 问题反馈

公开 Issue 仅包含脱敏后的复现步骤、版本和必要日志。涉及未公开漏洞或凭据时，发送至维护者邮箱 `kioswong@megawaytec.com`，不在公开 Issue、PR 或附件中提交秘密、真实设备数据或完整抓包。

邮件主题建议为 `[R2R Security] <问题概述>`，正文提供受影响版本、影响范围、最小复现和联系方式；证据附件先做脱敏，凭据内容通过双方确认的安全渠道传递。
