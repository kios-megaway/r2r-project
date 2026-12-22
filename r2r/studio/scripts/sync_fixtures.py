#!/usr/bin/env python3
"""Copy real YAML examples and extract literal specs without importing robot code."""
import ast
import hashlib
import json
from pathlib import Path
from source_snapshot import highlight
from primitive_catalog import discover_sources

root = Path(__file__).resolve().parents[2]
web = root / 'studio/web'
examples = {
    'comprehensive-reception': ('examples/comprehensive_reception/tasks.yaml', '综合迎宾 · 仲裁、服务与数据流'),
    'schema-arbitration-composed': ('examples/schema_driven_arbitration/tasks.composed.yaml', '服务契约仲裁 · 多步骤饮品服务'),
    'schema-arbitration': ('examples/schema_driven_arbitration/tasks.yaml', '服务契约仲裁 · 饮品点单'),
    'reception': ('examples/reception_arbitration/diagram.yaml', '迎宾接待 · 0.7.0 意图仲裁'),
    'reception-composed': ('examples/reception_arbitration/composed.yaml', '迎宾接待 · 完整组合服务'),
    'vla': ('examples/vla_task/tasks.yaml', 'VLA · 相同原语的两种调用'),
    'fulfillment': ('config/fulfillment/tasks.yaml', '前置仓 · 单次目标'),
    'resident': ('config/resident-operations/pipeline-tasks.yaml', '常驻操作 · 结果驱动'),
    'foreach': ('config/fulfillment/foreach-tasks.yaml', '有界 foreach · 实验'),
    'simple': ('config/resident-operations/simple-tasks.yaml', '内置目标 · 简洁操作任务'),
}
index = []
for key, (source, title) in examples.items():
    raw = (root / source).read_bytes()
    (web / 'public/examples' / f'{key}.yaml').write_bytes(raw)
    index.append({'id': key, 'title': title, 'source': source, 'sha256': hashlib.sha256(raw).hexdigest()})
(web/'src/data/examples.json').write_text(json.dumps(index, ensure_ascii=False, indent=2)+'\n')
specs = []
source_dir = web / 'public/primitive-sources'
source_dir.mkdir(exist_ok=True)
source_hashes = set()
directories = [root/'primitives/python', root/'examples/single_file_primitive',
               root/'examples/multi_algorithm_inference/primitives/python']
for folder in ('reception_arbitration', 'vla_task', 'schema_driven_arbitration', 'comprehensive_reception'):
    directories.append(root/'examples'/folder/'primitives')
files = discover_sources(directories)

def static_value(node, names=None):
    # Restricted AST data reader: no eval, imports, attribute access or calls.
    names = names or {}
    if isinstance(node, ast.Name) and node.id in names:
        return names[node.id]
    if isinstance(node, ast.Dict):
        return {static_value(k, names): static_value(v, names) for k, v in zip(node.keys, node.values)}
    if isinstance(node, (ast.List, ast.Tuple)):
        return [static_value(v, names) for v in node.elts]
    if isinstance(node, ast.ListComp) and len(node.generators) == 1:
        gen = node.generators[0]
        if gen.ifs or gen.is_async:
            raise ValueError('dynamic comprehension')
        values = static_value(gen.iter, names)
        result = []
        for value in values:
            target = gen.target
            local = dict(names)
            if isinstance(target, ast.Name):
                local[target.id] = value
            elif isinstance(target, ast.Tuple) and all(isinstance(v, ast.Name) for v in target.elts):
                local.update(zip((v.id for v in target.elts), value))
            else:
                raise ValueError('dynamic comprehension target')
            result.append(static_value(node.elt, local))
        return result
    return ast.literal_eval(node)

def request_hints(class_node):
    """Direct request accesses are completion hints, not a validated schema."""
    method = next((m for m in class_node.body if isinstance(m, (ast.FunctionDef, ast.AsyncFunctionDef)) and m.name == 'serve'), None)
    if method is None or len(method.args.args) < 2:
        return []
    request_name = method.args.args[1].arg
    hints = {}
    for access in ast.walk(method):
        key, default_node = None, None
        if isinstance(access, ast.Subscript) and isinstance(access.value, ast.Name) and access.value.id == request_name:
            key = access.slice
        elif isinstance(access, ast.Call) and isinstance(access.func, ast.Attribute) and access.func.attr == 'get' and isinstance(access.func.value, ast.Name) and access.func.value.id == request_name and access.args:
            key = access.args[0]
            default_node = access.args[1] if len(access.args) > 1 else None
        if not isinstance(key, ast.Constant) or not isinstance(key.value, str):
            continue
        hint = hints.setdefault(key.value, {'name': key.value, 'summary': 'serve() 读取的请求字段；具体约束见原语实现'})
        if default_node is not None:
            try:
                hint['default'] = static_value(default_node)
                value = hint['default']
                hint['type'] = 'boolean' if isinstance(value, bool) else 'number' if isinstance(value, (int, float)) else 'string' if isinstance(value, str) else 'object' if isinstance(value, dict) else 'array' if isinstance(value, list) else 'any'
            except ValueError:
                pass
    return list(hints.values())

for file, source_form in files:
    try:
        module = ast.parse(file.read_text())
    except (SyntaxError, UnicodeError):
        continue
    constants = {}
    for node in module.body:
        if isinstance(node, (ast.Assign, ast.AnnAssign)):
            try:
                value = static_value(node.value, constants)
                for target in node.targets if isinstance(node, ast.Assign) else [node.target]:
                    if isinstance(target, ast.Name):
                        constants[target.id] = value
            except (ValueError, TypeError, KeyError):
                pass
        if not isinstance(node, ast.ClassDef):
            continue
        for decorator in node.decorator_list:
            if not isinstance(decorator, ast.Call) or not isinstance(decorator.func, ast.Attribute) or decorator.func.attr != 'primitive':
                continue
            kws = {k.arg: k.value for k in decorator.keywords}
            try:
                name = static_value(kws['name'], constants)
            except (ValueError, KeyError):
                continue
            try:
                spec = static_value(kws['spec'], constants)
            except (ValueError, KeyError):
                spec = None
            if not isinstance(name, str):
                continue
            raw = file.read_bytes()
            source_hash = hashlib.sha256(raw).hexdigest()
            relative_path = str(file.relative_to(root))
            segments, warning = highlight(raw.decode('utf-8'))
            snapshot = {'source': relative_path, 'sourceHash': source_hash, 'segments': segments, 'warning': warning}
            (source_dir / f'{source_hash}.json').write_text(json.dumps(snapshot, ensure_ascii=False)+'\n')
            source_hashes.add(source_hash)
            model_arbiter = any(isinstance(base, ast.Attribute) and isinstance(base.value, ast.Name)
                                and base.value.id == 'r2r' and base.attr == 'Arbitrator' for base in node.bases)
            try:
                version = static_value(kws['version'], constants) if 'version' in kws else (spec or {}).get('version')
            except (ValueError, TypeError):
                version = None
            specs.append({'id': name, 'version': version, 'summary': spec.get('summary', '') if spec else '接口含动态表达式，离线快照未解析',
                          'operationProtocol': spec.get('operation_protocol') if spec else None,
                          'supportsService': model_arbiter or any(isinstance(m, (ast.FunctionDef, ast.AsyncFunctionDef)) and m.name == 'serve' for m in node.body),
                          'supportsArbitration': model_arbiter or any(isinstance(m, (ast.FunctionDef, ast.AsyncFunctionDef)) and m.name == 'arbitrate' for m in node.body),
                          'serviceRequestHints': request_hints(node),
                          **({'requestSchema': spec['request_schema']} if spec and 'request_schema' in spec else {}),
                          'resultChannels': spec.get('result_channels', []) if spec else [],
                          'emits': spec.get('emits', []) if spec else [],
                          'sourceForm': source_form, 'declared': spec is not None, 'args': spec.get('args', []) if spec else [],
                          'inputs': spec.get('inputs', []) if spec else [], 'outputs': spec.get('outputs', []) if spec else [],
                          'source': str(file.relative_to(root)), 'sourceHash': hashlib.sha256(file.read_bytes()).hexdigest(),
                          'simulation': name.startswith(('R2R.Test.', 'R2R.FC.', 'R2R.Example.', 'R2R.Mock.')) and name != 'R2R.FC.Goal.WebSocket'})
(web/'src/data/catalog.json').write_text(json.dumps({'origin': '本地 Python AST 字面量提取（未 import）', 'specs': specs}, ensure_ascii=False, indent=2)+'\n')
print(f'Copied {len(index)} real YAML examples; {len(specs)} catalog entries. No primitives imported.')

# Only remove obsolete generated snapshots in this dedicated asset directory.
for file in source_dir.glob('*.json'):
    if file.stem not in source_hashes:
        file.unlink()
print(f'Copied {len(source_hashes)} read-only Python source snapshots with token highlighting.')
