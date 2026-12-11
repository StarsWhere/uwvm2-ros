#!/usr/bin/env python3
"""Sign the fixed guests with a disposable, separate test-only WSEA authority."""
import argparse
import datetime
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess

SUITES = {
    'communication': ('permission-denial', 'message-surge', 'deployment', 'navigation-operation'),
    'lifecycle': ('deployment-recovery', 'wasm-crash-isolation'),
}


def sha(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def run(*command):
    result = subprocess.run(list(map(str, command)), capture_output=True, timeout=90)
    if result.returncode:
        raise RuntimeError(Path(command[0]).name + ': ' + result.stderr.decode(errors='replace')[-3000:])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('fixture', 'authority', 'modules', 'cosign', 'pki-helper'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--valid-seconds', type=int, default=21600)
    parser.add_argument('--suite', choices=SUITES, default='communication')
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error('test VM rollback state must be assigned to guest uid 10001 by root')
    root, authority = args.fixture.resolve(), args.authority.resolve()
    if root.exists() or authority.exists() or root == authority or root in authority.parents or authority in root.parents:
        parser.error('fixture and authority must be separate new directories')
    if not 60 <= args.valid_seconds <= 21600:
        parser.error('test signature lifetime must be 60 to 21600 seconds')
    images = args.modules.resolve(strict=True)
    manifest = json.loads((images/'manifest.json').read_bytes())
    for name in SUITES[args.suite]:
        path = images/(name+'.wasm')
        if sha(path) != manifest['artifacts'][name]['sha256'] or path.stat().st_size != manifest['artifacts'][name]['bytes']:
            raise ValueError('Frozen guest bytes differ: ' + name)
    spec = importlib.util.spec_from_file_location('qualification_test_pki', args.pki_helper.resolve(strict=True))
    support = importlib.util.module_from_spec(spec); spec.loader.exec_module(support)
    os.umask(0o077)
    ca = support.Fixtures(authority).pki('scenario-qualification', family='ED25519')
    root.mkdir(mode=0o711, parents=True); root.chmod(0o711)
    now = datetime.datetime.now(datetime.timezone.utc)
    stamp = lambda seconds: (now + datetime.timedelta(seconds=seconds)).strftime('%Y-%m-%dT%H:%M:%SZ')
    result = {'schema':'wros.test-signed-qualification.v1', 'purpose':'disposable-test-only',
              'signerSpkiSha256':ca['pin'], 'notBefore':stamp(-60), 'notAfter':stamp(args.valid_seconds), 'scenarios':{}}
    # WSEA import families: managed Preview 1 clocks use bit 0, ROS uses bit 5.
    policy_capabilities = '1' if args.suite == 'lifecycle' else '32'
    for name in SUITES[args.suite]:
        module_capabilities = '0' if name == 'wasm-crash-isolation' else policy_capabilities
        case = root/name; bundle = case/'bundle'; policies = case/'policies'
        bundle.mkdir(mode=0o700, parents=True); case.chmod(0o711); policies.mkdir(mode=0o755); policies.chmod(0o755)
        shutil.copyfile(ca['root'], policies/'root.pem')
        shutil.copyfile(ca['certificate'], policies/'signer.pem')
        primary, vm = case/'primary-state', case/'vm-state'
        policy, vm_policy = policies/'primary.policy', policies/'vm.policy'
        run(args.cosign, 'wasm', 'secure', 'policy-init', '--output', policy, '--state-dir', primary,
            '--trust-root', policies/'root.pem', '--certificate', ca['certificate'], '--module-id', 'scenario.main',
            '--algorithms', 'Ed25519', '--capabilities', policy_capabilities)
        signed = bundle/'main.wasm'
        run(args.cosign, 'wasm', 'secure', 'sign', images/(name+'.wasm'), '--policy', policy,
            '--key', ca['key'], '--certificate', ca['certificate'], '--crl', ca['crl'],
            '--module-id', 'scenario.main', '--module-version', '1', '--algorithm', 'Ed25519', '--capabilities', module_capabilities,
            '--not-before', result['notBefore'], '--not-after', result['notAfter'], '--output', signed)
        run(args.cosign, 'wasm', 'secure', 'verify', signed, '--policy', policy)
        vm.mkdir(mode=0o700); (vm/'state').write_text('UWVM-WSEA-STATE-1\n0 0 -\n', encoding='ascii')
        os.chown(vm,10001,10001); os.chown(vm/'state',10001,10001)
        body = policy.read_text(encoding='utf-8')
        old, new = 'state_dir='+str(primary), 'state_dir='+str(vm)
        if body.count(old) != 1:
            raise RuntimeError('Unexpected WSEA policy state directory')
        vm_policy.write_text(body.replace(old,new), encoding='utf-8')
        for path in policies.iterdir(): path.chmod(0o644)
        result['scenarios'][name] = {'unsignedSha256':sha(images/(name+'.wasm')),
            'signedSha256':sha(signed), 'bytes':signed.stat().st_size,
            'policySha256':sha(policy), 'vmPolicySha256':sha(vm_policy)}
    (root/'manifest.json').write_text(json.dumps(result,sort_keys=True,indent=2)+'\n', encoding='utf-8')
    print(json.dumps(result,sort_keys=True))


if __name__ == '__main__':
    main()
