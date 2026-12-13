#!/bin/bash
# Preview one complete qualification suite in a disposable development VM.
set -eu
umask 077
fixture=/tmp/fixture
if [[ -d "$fixture/cases/deployment-recovery" ]]; then
  scenarios=(deployment-recovery wasm-crash-isolation)
  dds=false
else
  scenarios=(deployment permission-denial message-surge navigation-operation)
  dds=true
fi

# Validate the full assembly before previewing even the first case.
python3 - "$fixture" "$dds" "${scenarios[@]}" <<'PY'
import hashlib, json, sys
from pathlib import Path

fixture = Path(sys.argv[1])
dds = sys.argv[2] == 'true'
names = sys.argv[3:]
cases, sros = fixture / 'cases', fixture / 'sros'
if {item.name for item in cases.iterdir()} != {*names, 'index.json'}:
    raise ValueError('Expected one complete qualification suite')
rows = json.loads((cases / 'index.json').read_bytes())['scenarios']
if sorted(row['scenario'] for row in rows) != sorted(names):
    raise ValueError('Qualification index differs from the assembled suite')
if (sros / 'observer.py').exists() != dds or (sros / 'rigs').exists() == dds:
    raise ValueError('Unexpected rig layout for this suite')
if not dds and {item.name for item in (sros / 'rigs').iterdir()} != set(names):
    raise ValueError('Expected both lifecycle rigs')
for name in names:
    case = cases / name
    rig = sros / 'observer.py' if dds else sros / 'rigs' / name
    if case.is_symlink() or rig.is_symlink():
        raise ValueError('Unexpected link for ' + name)
    job = json.loads((case / 'job.json').read_bytes())
    if job['selection']['scenarioId'] != name:
        raise ValueError('Unexpected qualification case: ' + name)
    if hashlib.sha256(rig.read_bytes()).hexdigest() != job['scenario']['rig']['sha256']:
        raise ValueError('Qualification rig differs: ' + name)
    for path in (case / 'scenario-template.json', case / 'communication-grants.json'):
        if path.is_symlink() or path.exists() != dds or (dds and not path.is_file()):
            raise ValueError('Unexpected DDS inputs for ' + name)
PY

install -d -m 0755 /opt/wasmros/bin /opt/wasmros/rigs /opt/wasmros/policies /run/wros/guest/bundle /run/wros/guest/bundles
if [[ "$dds" = true ]]; then
  install -d -m 0755 /opt/wasmros/trust/sros
fi
install -d -m 0700 /run/wros/guest/scratch
install -m 0755 "$fixture/sros/runtime" /opt/wasmros/bin/uwvm2-ros
install -m 0755 "$fixture/sros/deployer" /opt/wasmros/bin/wros-deployer
install -m 0755 "$fixture/sros/cosign" /opt/wasmros/bin/cosign
install -m 0644 "$fixture/sros/policies/"* /opt/wasmros/policies/
sh "$fixture/sros/prepare-state.sh"
mkdir /sys/fs/cgroup/wros-guest-workloads
runtime=$(sha256sum /opt/wasmros/bin/uwvm2-ros); runtime=${runtime%% *}
deployer=$(sha256sum /opt/wasmros/bin/wros-deployer); deployer=${deployer%% *}
echo "P3_PLAN_RUNTIME_SHA256=$runtime"
echo "P3_PLAN_DEPLOYER_SHA256=$deployer"
initial_state=$(sha256sum /tmp/sros-state/{primary,vm}/state)
for scenario in "${scenarios[@]}"; do
  source="$fixture/cases/$scenario"
  if [[ "$dds" = true ]]; then
    install -m 0755 "$fixture/sros/observer.py" "/opt/wasmros/rigs/$scenario"
    install -m 0644 "$source/scenario-template.json" "/opt/wasmros/trust/sros/$scenario.json"
  else
    mode=0755
    if [[ "$scenario" = deployment-recovery ]]; then mode=0644; fi
    install -m "$mode" "$fixture/sros/rigs/$scenario" "/opt/wasmros/rigs/$scenario"
  fi
  target="/run/wros/guest/bundles/$scenario"
  mkdir "$target"
  cp -a "$source/." "$target/"
  mv "$target/deployment.xml" "$target/scenario.xml"
  mount --bind "$target" /run/wros/guest/bundle
  mount -o remount,bind,ro /run/wros/guest/bundle
  echo "P3_SCENARIO_BEGIN=$scenario"
  /opt/wasmros/bin/wros-deployer scenario-plan /run/wros/guest/bundle/scenario.xml \
    --policy-root /opt/wasmros/policies --cosign /opt/wasmros/bin/cosign \
    --scratch-directory /run/wros/guest/scratch --runtime /opt/wasmros/bin/uwvm2-ros \
    --cgroup-parent /sys/fs/cgroup/wros-guest-workloads \
    --scenario-rig "/opt/wasmros/rigs/$scenario" --scenario-case "$scenario" --scenario-dds "$dds"
  current_state=$(sha256sum /tmp/sros-state/{primary,vm}/state)
  test "$current_state" = "$initial_state"
  echo "P3_SCENARIO_END=$scenario"
  umount /run/wros/guest/bundle
done
