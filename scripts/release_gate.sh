#!/usr/bin/env bash
# Run the same public-source/build/test gates locally and in CI.
set -euo pipefail
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$project_root"
release_version="$(cat r2r/VERSION)"
release_arch="$(uname -m)"
release_work="${R2R_RELEASE_WORK:-$project_root/artifacts/release-$release_version-$release_arch}"
mkdir -p "$release_work/cache" "$release_work/logs" "$project_root/.local/t"
# UNIX-domain socket addresses must fit the platform path limit.
export TMPDIR="$project_root/.local/t"
export PIP_CACHE_DIR="$release_work/cache/pip"
export npm_config_cache="$release_work/cache/npm"
export PLAYWRIGHT_BROWSERS_PATH="${PLAYWRIGHT_BROWSERS_PATH:-$release_work/cache/playwright}"
release_python="${R2R_RELEASE_PYTHON:-python3}"
release_cmake="${R2R_RELEASE_CMAKE:-cmake}"
release_ctest="${R2R_RELEASE_CTEST:-ctest}"
release_build="${R2R_BUILD_DIR:-$release_work/build}"
release_jobs="${R2R_RELEASE_JOBS:-4}"
check_package_checkout() {
    runtime_commit=$(git rev-parse HEAD)
    if ! git cat-file -e HEAD:r2r/VERSION || [ -n "$(git status --porcelain)" ]; then
        echo "Release packaging requires a clean checkout with tracked runtime sources" >&2
        exit 1
    fi
}
if [ "${R2R_RELEASE_PACKAGE:-0}" = 1 ]; then
    check_package_checkout
fi
"$release_python" - "$release_ctest" <<'PYCTEST'
import re, subprocess, sys
output = subprocess.check_output([sys.argv[1], '--version'], text=True)
match = re.search(r'version (\d+)\.(\d+)', output)
if not match or tuple(map(int, match.groups())) < (3, 21):
    raise SystemExit('Release gates require CTest >= 3.21 for --test-dir and JUnit reports')
PYCTEST
"$release_python" -c 'import yaml, websockets' || {
    echo "Install PyYAML and websockets in the interpreter selected by R2R_RELEASE_PYTHON" >&2
    exit 1
}
"$release_python" scripts/check_public_workspace.py
"$release_python" scripts/check_developer_docs.py
"$release_python" -m unittest discover -s tests -p 'test_*.py'
"$release_python" r2r/packaging/check_developer_release.py --strict
"$release_python" r2r/packaging/test_release_materials.py
release_options=(-DCMAKE_BUILD_TYPE=Release -DPython3_EXECUTABLE="$(command -v "$release_python")" -DPYTHON_EXECUTABLE="$(command -v "$release_python")")
if [ -n "${R2R_ZENOHC_LIB:-}" ]; then release_options+=(-DR2R_ZENOHC_LIB="$R2R_ZENOHC_LIB"); fi
if [ -n "${R2R_PYBIND11_SOURCE:-}" ]; then release_options+=(-DFETCHCONTENT_SOURCE_DIR_PYBIND11="$R2R_PYBIND11_SOURCE"); fi
"$release_cmake" -S r2r -B "$release_build" "${release_options[@]}"
"$release_cmake" --build "$release_build" -j "$release_jobs"
"$release_ctest" --test-dir "$release_build" --output-on-failure --output-junit "$release_work/logs/ctest.xml" -j 2
for release_guide_language in zh en; do
    release_guide_run="$(mktemp -d "$release_work/guide-$release_guide_language-XXXXXX")"
    "$release_python" scripts/verify_developer_quick_reference.py --build "$release_build" \
        --language "$release_guide_language" --work "$release_guide_run/scenario" \
        > "$release_work/logs/developer-quick-reference-$release_guide_language.log" 2>&1 || {
        cat "$release_work/logs/developer-quick-reference-$release_guide_language.log" >&2
        exit 1
    }
done
if [ "${R2R_RELEASE_STUDIO:-1}" = 1 ]; then
    R2R_TEST_BUILD="$(realpath "$release_build")" \
    R2R_TEST_PYTHON_HOME="$("$release_python" -c 'import sys; print(sys.base_prefix)')" \
        "$release_python" -m unittest discover -s r2r/studio/tests -p 'test_*.py'
    (
        cd r2r/studio/web
        npm ci
        npm run sync-fixtures
        npm test
        npm run build
        if [ -n "${STUDIO_CHROME:-}" ]; then
            [ -x "$STUDIO_CHROME" ] || { echo "STUDIO_CHROME is not executable: $STUDIO_CHROME" >&2; exit 1; }
        else
            npx playwright install --only-shell chromium
        fi
        npm run test:e2e
    )
fi
if [ "${R2R_RELEASE_ROS:-0}" = 1 ]; then
    : "${ROS_DISTRO:?Source the supported ROS environment before the ROS gate}"
    PYTHONPATH="$project_root/r2r/ros2/ros2_r2r_bridge:$project_root/r2r/python_sdk:${PYTHONPATH:-}" \
        "$release_python" -m pytest -q r2r/ros2/ros2_r2r_bridge/test --ignore=r2r/ros2/ros2_r2r_bridge/test/e2e
fi
if [ "${R2R_RELEASE_PACKAGE:-0}" = 1 ]; then
    : "${R2R_CARGO_MATERIALS:?Generate locked Cargo dependency material first}"
    check_package_checkout
    export R2R_SOURCE_COMMIT="$runtime_commit" R2R_WORKSPACE_COMMIT="$(git rev-parse HEAD)"
    export R2R_BUILD_DIR="$release_build" R2R_DIST_FORMAT=zip
    bash r2r/packaging/build_dist.sh
fi
