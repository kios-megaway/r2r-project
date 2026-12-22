# Contributing

[English](CONTRIBUTING.en.md) · [简体中文](CONTRIBUTING.md)

Maintain the [English handbook](docs/en/developer-guide/README.md) and [Chinese handbook](docs/developer-guide/README.md) together. Keep the runtime, SDKs, documentation and tests in the same commit. `r2r/` is an ordinary source directory. See the [runtime contribution guide](r2r/CONTRIBUTING.md) for coding and compatibility requirements.

## Scope

- Keep public configuration templates in `config/`. Resolve relative paths from the configuration file's directory.
- Put primitive, task and hardware examples in `r2r/examples/`. Reserve the top-level `examples/` for workspace integration.
- Write logs, test output, databases, captures and deployment settings to `.local/` or outside the checkout. Do not commit credentials, model weights or unauthorized device data. Preserve third-party licenses and notices.

## Verification

```bash
python3 scripts/check_public_workspace.py
python3 scripts/check_developer_docs.py
python3 -m unittest discover -s tests -v
python3 r2r/packaging/check_developer_release.py --strict
git diff --check
python3 scripts/check_public_workspace.py --staged
```

Review `git diff --cached --stat` and `git diff --cached` before committing. The default source check covers tracked files still present and new non-ignored files. `--staged` checks the index, even if the working copy has changed.

Automated checks do not replace application regressions, manual disclosure review or hardware safety checks. Contributions are submitted under [Apache License 2.0](LICENSE); third-party content retains its original terms.
