# Python and Worker Environments

[Handbook](../README.md) · [简体中文](../../../developer-guide/system/environments.md)

A Python environment selects an interpreter, standard library, packages, primitive directory, and compatible Worker. Python minor versions must match the linked libpython ABI and available Worker; an arbitrary virtual environment is not sufficient by itself.

The Runtime ZIP's `setup.sh` prepares its default `venv/`. Execute scripts directly with `./venv/bin/python`. Named environments live under `venvs/NAME/`; use CLI environment/project commands to create or register them. `ENVIRONMENTS` records bundled versions and link-only availability.

```bash
./bin/r2r_cli --locale en env list
./bin/r2r_cli --locale en env create vision --python 3.11
```

The second command is optional and requires that the package supports that Python version. Follow its printed configuration instructions or use project environment registration. `env create --link PATH` uses an existing interpreter/environment and still requires a compatible Worker.

Declare `environment` on primitives that require a named environment. Install model/device dependencies there and verify discovery and execution on the target node. Native primitives use Native Workers and their C++ dependency/ABI contract.

For environment migration, preserve reproducible requirements and matching runtime materials. Review import output for missing wheels or unavailable Workers, then repeat [delivery acceptance](../deployment.md).
