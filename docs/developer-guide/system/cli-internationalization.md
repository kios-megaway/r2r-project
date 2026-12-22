# CLI 语言选择

[开发者手册](../README.md) · [部署与运行](README.md) · [English](../../en/developer-guide/system/cli-internationalization.md)

使用 `--locale en`、`--locale zh` 或 `--locale auto` 选择全局界面语言。`--locale en` 和 `--locale=en` 均可使用。选项在命令分发前生效，包括离线命令和交互式脚手架。

```bash
./bin/r2r_cli --locale en help
./bin/r2r_cli --locale zh new primitive --help
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 status
```

`--lang python|cpp` 用于指定原语实现语言。创建 `textlab` 项目后，可用英文提示生成 C++ 原语：

```bash
./bin/r2r_cli --locale en new primitive --config projects/textlab/config/node.yaml \
  R2R.Acme.NativeEcho --lang cpp --author acme --version 0.1.0
```

## 默认值与优先级

显式的 `--locale` 优先级最高，其次是 `R2R_LANG`、`LC_ALL`、`LC_MESSAGES` 和 `LANG`。`auto` 按此顺序读取环境变量。`en_US.UTF-8` 和 `zh_CN.UTF-8` 等区域名会选择对应语言。空值或不支持的区域，包括 `C` 和 `C.UTF-8`，回退到英文。不支持的显式选项会返回状态码 2 并显示用法错误。

单条命令可以通过环境变量选择英文，而无需修改 shell 的系统区域设置：

```bash
R2R_LANG=en ./bin/r2r_cli project create projects/textlab \
  --name textlab --interface-ip 127.0.0.1 </dev/null
```

语言选择会改变程序生成的帮助、提示、标签和说明文本。能力 ID、文件约定、命令名、Schema 字段、状态码、用户字符串和 JSON 数据保持协议值。后端消息和用户提供的摘要按生产方返回的内容显示。

## 维护翻译

CLI 使用 `r2r::cli::tr()` 标记界面文字。英文词表维护在 `r2r/r2r_core/locales/en.json`，并编译进二进制，因此解压后的 Runtime ZIP 可以离线使用两种语言。修改消息时保持 printf 和格式化占位符不变，再用仓库词表工具重新编译。长帮助文本应与 CLI 实际输出一起复核。

在源码仓库根目录执行以下命令后重新构建 CLI。不要直接编辑生成的 `cli_messages.inc`。

```bash
python3 r2r/r2r_core/locales/compile_catalog.py
python3 r2r/r2r_core/locales/compile_catalog.py --check
```
