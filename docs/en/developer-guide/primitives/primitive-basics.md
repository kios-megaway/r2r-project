# Primitive Identity and Lifecycle

[Handbook](../README.md) · [简体中文](../../../developer-guide/primitives/primitive-basics.md)

A Python primitive declares its public identity with `@r2r.primitive` and derives from `r2r.R2RPrimitiveBase`. The decorator supplies discovery metadata; the loader expects the exported `UserPrimitive` alias. The [quick reference](../quick-reference.md#4-create-and-test-primitives) contains complete execute, handler, and arbiter implementations.

## Identity

| Layer | Example |
| --- | --- |
| Capability ID | `R2R.Acme.Normalize__acme` |
| Development module | `R2R_Acme_Normalize__acme.py` |
| Task selection | `action: R2R.Acme.Normalize__acme` |
| Version-pinned selection | `action: R2R.Acme.Normalize__acme@0.1.0` |

ID segments start with an ASCII letter and contain ASCII letters/digits. The optional final `__author` suffix contains ASCII letters/digits. The required `author` metadata records the provider; runtime metadata and the ID suffix need not be identical. New third-party scaffolds append the selected author identifier; `--official` creates an unsuffixed official ID.

Separate authors have separate IDs. Separate versions of one ID install independently. Keep source module filenames stable during development and let the installer create versioned package directories. Select capabilities by their full registered ID rather than importing a versioned installation directory as a Python module.

## Entry points

`execute()` implements a finite operation or a cooperative continuous loop. Ordinary arguments arrive in `self.params`; return named values through a result object. `serve(request, context)` implements one validated request and can be used by an ordinary step or a shared service. `arbitrate(event, context)` returns a scheduling decision.

For request handlers, use `configure(config)` → `setup()` → `serve()` → `teardown()`. An ordinary call releases its resources after the call; a shared owner reuses them between requests. `teardown()` must tolerate partial initialization.

`init(config)` and `cleanup()` belong to the Worker's cached primitive-instance lifetime. Use them only when that broader lifetime is intentional. New request-handler resources normally belong in `setup()/teardown()`.

## Parameter and result boundaries

| Declaration | Purpose | Access |
| --- | --- | --- |
| `args` | Ordinary/initialization parameters | `self.params` |
| `config_schema` | Configurable instance options | `self.config` |
| `request_schema` | One business request | `request` |
| `result_channels` | Named return values | Returned dictionary/result |
| `inputs/outputs` | Typed Stream or Blob ports | Port APIs |

Use `context.cancelled()` inside request handling and `r2r.is_cancelled()` in custom execute loops. Keep I/O bounded so cancellation can be observed. For an explicit failure return `context.result(success=False, message=...)`; a `success` key inside an ordinary business dictionary remains business data.

Next: [spec contracts](primitive-spec.md) and [local testing](testing-and-debugging.md).
