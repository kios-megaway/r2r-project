#!/usr/bin/env python3
"""Read-only readiness report for the public SDK/source. Does not assign licenses."""
import argparse
import json
import re
from pathlib import Path
import sys
import ast
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SDK = ROOT / 'python_sdk/r2r'
RUNTIME = ROOT / 'r2r_core/python_runtime/r2r'
SHARED = sorted(path.relative_to(SDK) for path in SDK.rglob('*.py')
                if (RUNTIME / path.relative_to(SDK)).is_file())


def release_material_paths(root):
    tracked = subprocess.run(['git', '-C', str(root), 'ls-files', '-z'],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
    if tracked.returncode == 0:
        paths = tracked.stdout.decode().split('\0')
    else:
        # git archive has no Git index. Inspect its source tree instead.
        excluded = {'.git', '.local', '.venv', 'venv', 'venvs', 'node_modules',
                    'dist', '__pycache__', '.pytest_cache'}
        paths = [str(p.relative_to(root)) for p in root.rglob('*') if p.is_file() and
                 not any(part in excluded or part.startswith('build')
                         for part in p.relative_to(root).parts[:-1])]
    return paths


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--strict', action='store_true', help='also fail on unresolved public-release prerequisites')
    args = parser.parse_args()
    checks = []
    def record(name, passed, detail, prerequisite=False):
        checks.append(dict(name=name, passed=bool(passed), detail=detail, prerequisite=prerequisite))
    record('sdk-module-coverage', {'__init__.py','management.py','base.py','core.py','resources.py','memory.py',
        'arbiter.py','monitoring.py','model_detection.py','camera.py','presence.py','msg/registry.py','msg/codec.py','interaction_tokens.py','interaction.py','interaction_gateway.py','model_stream.py','model_media.py','arbitration.py','model_arbitration.py','invocation.py','services.py','lifecycle.py','request_contract.py','ros.py','ros_contracts.py','ros_protocol.py'} <= {str(p) for p in SHARED},
        'all shared Python modules are compared, including the required public API modules')
    for name in SHARED:
        runtime = ROOT / 'r2r_core/python_runtime/r2r' / name
        sdk = ROOT / 'python_sdk/r2r' / name
        record('sdk-parity:' + str(name), sdk.is_file() and runtime.is_file() and sdk.read_bytes() == runtime.read_bytes(),
               'public SDK and Worker runtime copies must match')
    builtin = {str(path.relative_to(ROOT / 'msgs')): path.read_text()
               for path in sorted((ROOT / 'msgs').rglob('*.msg'))}
    record('sdk-builtin-messages',
           json.loads((SDK / 'msg/builtin.json').read_text()) == builtin and
           (SDK / 'msg/builtin.json').read_bytes() == (RUNTIME / 'msg/builtin.json').read_bytes(),
           'standalone message definitions match runtime and source schemas')
    for name in ('python_sdk/pyproject.toml', 'python_sdk/README.md', 'docs/developer/api.md',
                 'CONTRIBUTING.md', 'examples/developer_api/run_demo.py',
                 'r2r_core/tests/test_developer_api.py', 'schemas/session-events-v1.schema.json',
                 'docs/developer/changes-0.7.0.md', 'cpp_sdk/include/r2r/ros.hpp', 'ros2/services-actions.md',
                 'cpp_sdk/include/r2r/arbitration.hpp', 'schemas/arbitration-v2.schema.json',
                 'cpp_sdk/include/r2r/memory.hpp',
                 'primitives/python/R2R_Core_ConversationalArbiter.py',
                 'primitives/python/R2R_Perception_PresenceEvents.py',
                 'primitives/python/R2R_Perception_CameraStream.py', 'primitives/python/R2R_Perception_CameraObservation.py', 'msgs/example_interfaces/srv/AddTwoInts.srv', 'msgs/example_interfaces/action/Fibonacci.action'):
        record('entry:' + name, (ROOT / name).is_file(), 'developer entry point is included')
    license_path = ROOT / 'LICENSE'
    license_text = license_path.read_text() if license_path.is_file() else ''
    record('main-project-license', 'Apache License' in license_text and
           'Version 2.0, January 2004' in license_text and 'END OF TERMS AND CONDITIONS' in license_text,
           'R2R original code uses Apache-2.0; third-party terms remain separate', prerequisite=True)
    for name in ('NOTICE', 'THIRD_PARTY_NOTICES.md', 'deps/catch2/LICENSE_1_0.txt',
                 'deps/zenoh-c/LICENSE-APACHE', 'deps/zenoh-c/NOTICE.md',
                 'deps/zenoh-cpp/LICENSE-APACHE', 'deps/zenoh-cpp/NOTICE.md'):
        record('notice:' + name, (ROOT / name).is_file(), 'source-level dependency notices are retained')
    sdk_license = ROOT / 'python_sdk/LICENSE'
    record('sdk-license', sdk_license.is_file() and license_path.is_file() and
           sdk_license.read_bytes() == license_path.read_bytes(),
           'standalone SDK contains the project license')
    version = (ROOT / 'VERSION').read_text().strip()
    sdk_init = ast.parse((SDK / '__init__.py').read_text())
    sdk_version = next((node.value.value for node in sdk_init.body if isinstance(node, ast.Assign)
                       and any(isinstance(t, ast.Name) and t.id == '__version__' for t in node.targets)), None)
    metadata = (ROOT / 'python_sdk/pyproject.toml').read_text()
    frontend = json.loads((ROOT / 'studio/web/package.json').read_text())
    record('release-versions', bool(re.fullmatch(r'\d+\.\d+\.\d+', version)) and sdk_version == version and
           ('version = "' + version + '"') in metadata and frontend['version'] == version,
           'runtime, SDK metadata and Studio use the same release version')
    cmake = (ROOT / 'CMakeLists.txt').read_text()
    ros_xml = (ROOT / 'ros2/ros2_r2r_bridge/package.xml').read_text()
    ros_setup = (ROOT / 'ros2/ros2_r2r_bridge/setup.py').read_text()
    lock = json.loads((ROOT / 'studio/web/package-lock.json').read_text())
    record('release-metadata-parity',
           ('VERSION ' + version + ' LANGUAGES') in cmake and
           ('<version>' + version + '</version>') in ros_xml and
           bool(re.search(r"version\s*=\s*['\"]" + re.escape(version) + r"['\"]", ros_setup)) and
           lock['version'] == version and lock['packages']['']['version'] == version,
           'CMake, ROS bridge, Studio lock and runtime versions match')
    record('current-release-documents',
           (ROOT / ('docs/developer/changes-' + version + '.md')).is_file() and
           (ROOT / 'docs/developer/platform-support.md').is_file(),
           'current changelog and platform contract are included')
    # Inspect the Git index: ignored local deployment files may remain on disk.
    # Do not print secret contents or mutate local credentials.
    paths = release_material_paths(ROOT)
    forbidden = [name for name in paths if name and (name.startswith('certs/') or
                 Path(name).suffix.lower() in {'.key', '.pem', '.p12', '.pfx', '.onnx', '.pt', '.pth', '.safetensors', '.pyc', '.pyo'}
                 or Path(name).name == '.env' or Path(name).name.startswith('.env.'))]
    record('tracked-release-material', not forbidden,
           'Git index or source archive excludes deployment credentials and real model binaries' +
           (': ' + ', '.join(forbidden) if forbidden else ''))
    print(json.dumps(dict(checks=checks,
        source_checks_passed=all(c['passed'] for c in checks if not c['prerequisite']),
        public_release_ready=all(c['passed'] for c in checks)), indent=2))
    return int(any(not c['passed'] for c in checks if args.strict or not c['prerequisite']))


if __name__ == '__main__':
    sys.exit(main())
