#!/usr/bin/env bash
# Keep source, downloads and incremental builds in a persistent project directory.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
work="${1:-$here/../../../artifacts/deps/zenoh-0.11-r2r}"
mkdir -p "$work"; work="$(cd "$work" && pwd)"
commit=c4c58423940a50d864b5a255592f7349eefa1c75
[ -f "$work/c.tar.gz" ] || curl -fL --retry 3 "https://codeload.github.com/eclipse-zenoh/zenoh-c/tar.gz/refs/tags/0.11.0" -o "$work/c.tar.gz"
[ -f "$work/rust.tar.gz" ] || curl -fL --retry 3 "https://codeload.github.com/eclipse-zenoh/zenoh/tar.gz/$commit" -o "$work/rust.tar.gz"
(cd "$work" && printf '%s\n' \
 'a0ed1c19eca3c0db5b4c140c2a9cd84b471f1a427599ddf12ee1b4005d860e71  c.tar.gz' \
 '1edb427d5158c844132c09421d5437582091df6f4c56a3e30cbbcebc90251cb7  rust.tar.gz' | sha256sum -c -)
rust="$work/zenoh-$commit"; c="$work/zenoh-c-0.11.0"
patch_digest="$(cat "$here/"*.patch "$here/Cargo.lock" | sha256sum | cut -d ' ' -f1)"
if [ -f "$work/.r2r-patches.sha256" ]; then
    [ "$(cat "$work/.r2r-patches.sha256")" = "$patch_digest" ] || {
        echo "Patch set changed: select a new persistent build directory." >&2; exit 1;
    }
else
    [ ! -d "$c" ] && [ ! -d "$rust" ] || {
        echo "Unmarked source directories exist: select an empty build directory." >&2; exit 1;
    }
tar -xzf "$work/c.tar.gz" -C "$work"
tar -xzf "$work/rust.tar.gz" -C "$work"
patch -d "$rust" -p1 < "$here/routing-lifetime.patch"
patch -d "$rust" -p1 < "$here/keyexpr-empty-chunk.patch"
patch -d "$rust" -p1 < "$here/pipeline-ready-batch.patch"
patch -d "$rust" -p1 < "$here/transport-disconnect.patch"
# Resolve only pinned Zenoh workspace crates to the patched source. Retain exact
# crates.io versions/checksums via the supplied lockfile. No version upgrade.
python3 - "$rust" "$c" <<'PY'
import sys,re,json
from pathlib import Path
rust,c=map(Path,sys.argv[1:]);crates={}
for manifest in rust.rglob('Cargo.toml'):
 s=manifest.read_text();m=re.search(r'\[package\]([^\[]*)',s,re.S)
 if m:
  n=re.search(r'^name\s*=\s*"([^"]+)"',m[1],re.M)
  if n:crates[n[1]]=manifest.parent
p=c/'Cargo.toml';s=p.read_text()
for name in ['zenoh','zenoh-protocol','zenoh-ext','zenoh-util']:
 s=re.sub(r'(?m)^'+re.escape(name)+r'\s*=.*$',lambda m:re.sub(r'git\s*=\s*"[^"]+",\s*branch\s*=\s*"[^"]+"','path = '+json.dumps(str(crates[name])),m[0]),s)
s+='\n[patch."https://github.com/eclipse-zenoh/zenoh.git"]\n'
for name,path in sorted(crates.items()):s+=name+' = { path = '+json.dumps(str(path))+' }\n'
p.write_text(s)
PY
cp "$here/Cargo.lock" "$c/Cargo.lock"
    printf '%s\n' "$patch_digest" > "$work/.r2r-patches.sha256"
fi
workspace_backup="$work/.r2r-workspace.Cargo.toml"
if [ -f "$workspace_backup" ]; then cp "$workspace_backup" "$rust/Cargo.toml"; fi
cp "$rust/Cargo.toml" "$workspace_backup"
restore_workspace() { cp "$workspace_backup" "$rust/Cargo.toml"; }
trap restore_workspace EXIT
export CARGO_PROFILE_RELEASE_LTO=thin CARGO_PROFILE_RELEASE_CODEGEN_UNITS=8
# Populate crates.io cache if needed; registry versions/checksums are audited below.
# CARGO_NET_OFFLINE=true skips network when all locked crates are cached.
cargo fetch --manifest-path "$c/Cargo.toml"
cargo build --offline --manifest-path "$c/Cargo.toml" --release -j "${JOBS:-4}"
CARGO_PROFILE_TEST_DEBUG=0 CARGO_PROFILE_DEV_DEBUG=0 \
 cargo test --offline --manifest-path "$c/Cargo.toml" -p zenoh --lib r2r_ -j "${JOBS:-4}"
# Resolve transport tests separately from unrelated workspace dev-dependencies.
# The release dependency lock remains unchanged.
python3 - "$rust/Cargo.toml" <<'PYTEST'
import re,sys
from pathlib import Path
p=Path(sys.argv[1])
p.write_text(re.sub(r'members = \[.*?\n\]', 'members = ["io/zenoh-transport"]', p.read_text(), count=1, flags=re.S))
PYTEST
cp "$c/Cargo.lock" "$rust/Cargo.lock"
cargo fetch --manifest-path "$rust/Cargo.toml"
CARGO_TARGET_DIR="${CARGO_TARGET_DIR:-$c/target}" CARGO_PROFILE_TEST_DEBUG=0 CARGO_PROFILE_DEV_DEBUG=0 \
 cargo test --offline --manifest-path "$rust/Cargo.toml" -p zenoh-transport --lib common::pipeline -j "${JOBS:-4}"
diff -q "$here/../../zenoh-c/include/zenoh_concrete.h" "$c/include/zenoh_concrete.h"
diff -q "$here/../../zenoh-c/include/zenoh_commons.h" "$c/include/zenoh_commons.h"
python3 - "$here/Cargo.lock" "$c/Cargo.lock" <<'PYLOCK'
import sys,re
from pathlib import Path
def registry(path):
    records=[]
    for block in Path(path).read_text().split('[[package]]')[1:]:
        if 'source = "registry+' in block:
            fields=[]
            for key in ['name','version','source','checksum']:
                m=re.search(r'^'+key+r' = "([^"]+)"',block,re.M)
                fields.append(m[1] if m else '')
            records.append(tuple(fields))
    return sorted(records)
assert registry(sys.argv[1]) == registry(sys.argv[2]), 'registry lock versions/checksums changed'
PYLOCK
library="${CARGO_TARGET_DIR:-$c/target}/release/libzenohc.so"
sha256sum "$library"
echo "Built: $library (check glibc requirement on build host)"
