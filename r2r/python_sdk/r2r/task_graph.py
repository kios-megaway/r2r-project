"""Explicit, non-destructive Task graph migration; mirrored by core and Studio."""
import copy
import re


def migrate_task_graph(plan):
    """Materialize v1 arbitration barriers as dependencies and opt into graph v2.

    Service and arbitration preparation graphs already use explicit dependencies.
    Only the arbitration execution scopes need legacy ordering materialized.
    Existing v2 configurations are copied without adding any dependencies.
    """
    if not isinstance(plan, dict):
        raise ValueError('Task must be an object')
    version = plan.get('graph_version', 1)
    if type(version) is not int or version not in (1, 2):
        raise ValueError('graph_version must be 1 or 2')
    result = copy.deepcopy(plan)
    if version == 2:
        return result

    def arbitrated(node):
        return isinstance(node, dict) and ('arbitration' in node or 'on_intent' in node
               or any(arbitrated(child) for child in node.get('steps', [])))

    def migrate(scope):
        preceding, barrier = [], None
        for step in scope.get('steps', []):
            if not isinstance(step, dict) or not isinstance(step.get('step_id'), str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,80}', step['step_id']):
                raise ValueError('migration requires valid step IDs')
            if 'on_intent' in step:
                migrate(step)
                continue
            dependencies = preceding.copy() if 'steps' in step else [barrier + '.__settled__'] if barrier else []
            if dependencies:
                step['depends_on'] = {'and': [step['depends_on'], dependencies]} if 'depends_on' in step else dependencies
            preceding.append(step['step_id'] + '.__settled__')
            if 'steps' in step:
                barrier = step['step_id']
                migrate(step)

    if arbitrated(result):
        migrate(result)
    result['graph_version'] = 2
    return result


def main():
    import argparse
    import json
    from pathlib import Path
    parser = argparse.ArgumentParser(description='Migrate Task graph ordering to explicit dependencies')
    parser.add_argument('input', type=Path)
    parser.add_argument('--output', type=Path, required=True, help='A new output file; existing files are preserved')
    args = parser.parse_args()
    text = args.input.read_text()
    if args.input.suffix.lower() == '.json':
        document = json.loads(text)
    else:
        import yaml
        document = yaml.safe_load(text)
    if isinstance(document, dict) and 'tasks' in document:
        document = {**document, 'tasks': [migrate_task_graph(task) for task in document['tasks']]}
    else:
        document = migrate_task_graph(document)
    if args.output.suffix.lower() == '.json':
        output = json.dumps(document, ensure_ascii=False, indent=2) + '\n'
    else:
        import yaml
        output = yaml.safe_dump(document, allow_unicode=True, sort_keys=False)
    with args.output.open('x') as stream:
        stream.write(output)


if __name__ == '__main__':
    main()
