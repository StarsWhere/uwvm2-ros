#!/bin/bash
# Four independent qualification previews in one disposable development VM.
set -eu
umask 077
fixture=/tmp/fixture
install -d -m 0755 /opt/wasmros/bin /opt/wasmros/trust/sros /opt/wasmros/rigs /opt/wasmros/policies /run/wros/guest/bundle /run/wros/guest/bundles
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
initial_state=$(sha256sum /tmp/sros-state/primary/state); initial_state=${initial_state%% *}
for scenario in deployment permission-denial message-surge navigation-operation; do
  source="$fixture/cases/$scenario"
  python3 -c 'import json,sys; j=json.load(open(sys.argv[1])); assert j["selection"]["scenarioId"]==sys.argv[2]' "$source/job.json" "$scenario"
  install -m 0755 "$fixture/sros/observer.py" "/opt/wasmros/rigs/$scenario"
  install -m 0644 "$source/scenario-template.json" "/opt/wasmros/trust/sros/$scenario.json"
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
    --scenario-rig "/opt/wasmros/rigs/$scenario" --scenario-case "$scenario" --scenario-dds true
  current_state=$(sha256sum /tmp/sros-state/primary/state); current_state=${current_state%% *}
  test "$current_state" = "$initial_state"
  echo "P3_SCENARIO_END=$scenario"
  umount /run/wros/guest/bundle
done
