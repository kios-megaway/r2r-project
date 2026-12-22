# CLI Language Selection

[Handbook](../README.md) · [Runtime operation](README.md) · [简体中文](../../../developer-guide/system/cli-internationalization.md)

Select the interface language globally with `--locale en`, `--locale zh`, or `--locale auto`. Both `--locale en` and `--locale=en` are accepted. The option applies before command dispatch, including offline commands and interactive scaffolding.

```bash
./bin/r2r_cli --locale en help
./bin/r2r_cli --locale zh new primitive --help
./bin/r2r_cli --locale en --url ws://127.0.0.1:30928 status
```

`--lang python|cpp` continues to select the primitive implementation language. To generate C++ source using English prompts, combine the options:

```bash
./bin/r2r_cli --locale en new primitive --config projects/textlab/config/node.yaml \
  R2R.Acme.NativeEcho --lang cpp --author acme --version 0.1.0
```

## Defaults and precedence

An explicit `--locale` takes precedence over `R2R_LANG`, followed by `LC_ALL`, `LC_MESSAGES`, and `LANG`. `auto` uses that environment sequence. Locale names such as `en_US.UTF-8` and `zh_CN.UTF-8` select the corresponding language. Empty or unsupported environment locales, including `C` and `C.UTF-8`, fall back to English. An unsupported explicit option returns exit status 2 with a usage error.

For an individual command, an environment assignment can select English without changing your shell's system locale:

```bash
R2R_LANG=en ./bin/r2r_cli project create projects/textlab \
  --name textlab --interface-ip 127.0.0.1 </dev/null
```

Language selection changes program-owned help, prompts, labels, and generated explanatory text. Capability IDs, file conventions, command names, schema fields, status codes, user strings, and JSON payloads retain their protocol values. Backend-provided messages and user-supplied summaries are displayed as returned by their producer.

## Maintaining translations

The CLI marks presentation literals with `r2r::cli::tr()`. The English catalog is maintained in `r2r/r2r_core/locales/en.json` and compiled into the binary, so an extracted Runtime ZIP can use either language offline. Keep printf and formatting placeholders unchanged when updating a message, and regenerate the compiled catalog with the repository's catalog tool. Review long help blocks together with their CLI output.

Run these commands at the repository root and rebuild the CLI. Do not edit the generated `cli_messages.inc` directly.

```bash
python3 r2r/r2r_core/locales/compile_catalog.py
python3 r2r/r2r_core/locales/compile_catalog.py --check
```
