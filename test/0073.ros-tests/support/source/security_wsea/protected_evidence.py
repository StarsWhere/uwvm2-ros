#!/usr/bin/env python3
"""Exercise protected evidence selection using the production WSEA verifier."""
import argparse
import hashlib
import importlib.util
import os
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runner', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--receipt-runner', type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    output = args.output.resolve()
    output.mkdir(mode=0o700, parents=False, exist_ok=False)
    os.chmod(output, 0o700)
    spec = importlib.util.spec_from_file_location('matrix', Path(__file__).with_name('algorithm_matrix.py'))
    matrix = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(matrix)
    fixtures = matrix.Fixtures(output / 'producer', openssl='/usr/bin/openssl')
    signer = fixtures.pki('first')
    other = fixtures.pki('second')
    Path(signer['root']).parent.parent.chmod(0o700)
    Path(signer['root']).chmod(0o600)
    a = fixtures.module('first', 'ES256', signer)
    b = fixtures.module('second', 'ESP256', signer)
    def entry(item):
        module = Path(item['module'])
        return [Path(str(module) + '.sig.cose').read_bytes(), Path(signer['certificate']).read_bytes(), Path(signer['crl']).read_bytes()]
    first, second = entry(a), entry(b)
    garbage = [b'not-cose', b'not-a-certificate', b'not-a-crl']

    def pack(entries):
        payload = matrix.cbor([2, entries])
        section = matrix.uleb(len(matrix.SECTION_NAME)) + matrix.SECTION_NAME + payload
        return matrix.WASM + b'\0' + matrix.uleb(len(section)) + section

    def contribution_digest(value):
        framed = b'WSEA-evidence-1\0' + b''.join(len(part).to_bytes(8, 'big') + part for part in value)
        return hashlib.sha256(framed).hexdigest()

    def run(name, entries, chosen, *, bind=True, threshold=1, permitted=(), expected=0, full=None):
        directory = output / name
        directory.mkdir(mode=0o700)
        os.chmod(directory, 0o700)
        state = directory / 'state'
        state.mkdir(mode=0o700)
        os.chmod(state, 0o700)
        (state / 'state').write_text('UWVM-WSEA-STATE-1\n0 0 -\n')
        (state / 'state').chmod(0o600)
        image = pack(entries)
        module = directory / 'module.wasm'
        module.write_bytes(image)
        policy = fixtures.policy(signer, ['ES256', 'ESP256']).replace('@STATE_DIR@', str(state))
        for pin in permitted:
            policy += 'module_signer=matrix.app|' + pin + '\n'
        if threshold != 1:
            policy += 'module_threshold=matrix.app|' + str(threshold) + '\n'
        if bind:
            policy += 'module_delivery=matrix.app|' + (full or hashlib.sha256(image).hexdigest()) + '\n'
            for value in chosen:
                policy += 'module_evidence=matrix.app|' + value + '\n'
        policy_file = directory / 'policy'
        policy_file.write_text(policy)
        policy_file.chmod(0o600)
        result = subprocess.run([str(args.runner.resolve()), str(policy_file), str(module), 'matrix.app'],
                                capture_output=True, text=True, timeout=30)
        if result.returncode != expected:
            raise AssertionError(f'{name}: exit {result.returncode}, expected {expected}: {result.stdout} {result.stderr}')
        print(name + ': ' + result.stdout.strip())

    first_pin = contribution_digest(first)
    run('unlisted-garbage', [garbage, first], [first_pin])
    run('legacy-still-rejects', [garbage, first], [], bind=False, expected=2)
    run('changed-delivery', [garbage, first], [first_pin], full='0' * 64, expected=2)
    run('missing-listed', [garbage, first], [first_pin, '1' * 64], expected=2)
    invalid = list(first)
    invalid[0] = invalid[0][:-1] + bytes([invalid[0][-1] ^ 1])
    run('invalid-listed', [garbage, invalid], [contribution_digest(invalid)], expected=2)
    run('same-key-not-two', [first, second], [contribution_digest(first), contribution_digest(second)],
        threshold=2, permitted=[other['pin']], expected=2)

    def detached(name, entries, *, threshold=1, permitted=(), change_module=False, change_attachment=False, missing=False, expected=0):
        directory = output / name
        directory.mkdir(mode=0o700)
        os.chmod(directory, 0o700)
        state = directory / 'state'
        state.mkdir(mode=0o700)
        os.chmod(state, 0o700)
        (state / 'state').write_text('UWVM-WSEA-STATE-1\n0 0 -\n')
        (state / 'state').chmod(0o600)
        module = directory / 'module.wasm'
        module.write_bytes(matrix.WASM + (b'\0\x01\0' if change_module else b''))
        policy = fixtures.policy(signer, ['ES256', 'ESP256']).replace('@STATE_DIR@', str(state))
        for pin in permitted:
            policy += 'module_signer=matrix.app|' + pin + '\n'
        if threshold != 1:
            policy += 'module_threshold=matrix.app|' + str(threshold) + '\n'
        policy += 'module_delivery=matrix.app|' + hashlib.sha256(matrix.WASM).hexdigest() + '\n'
        for index, entry in enumerate(entries):
            data = matrix.cbor([1, *entry])
            attachment = directory / f'signature-{index}.wsea'
            if not missing or index != len(entries) - 1:
                attachment.write_bytes(data + (b'x' if change_attachment and index == 0 else b''))
                attachment.chmod(0o600)
            policy += 'module_evidence=matrix.app|' + contribution_digest(entry) + '\n'
            policy += 'module_detached=matrix.app|' + hashlib.sha256(data).hexdigest() + '|' + str(attachment) + '\n'
        (directory / 'unlisted-garbage').write_bytes(b'not evidence')
        policy_file = directory / 'policy'
        policy_file.write_text(policy)
        policy_file.chmod(0o600)
        result = subprocess.run([str(args.runner.resolve()), str(policy_file), str(module), 'matrix.app'],
                                capture_output=True, text=True, timeout=30)
        if result.returncode != expected:
            raise AssertionError(f'{name}: exit {result.returncode}, expected {expected}: {result.stdout} {result.stderr}')
        print(name + ': ' + result.stdout.strip())

    detached('detached-valid', [first])
    detached('detached-module-changed', [first], change_module=True, expected=2)
    detached('detached-attachment-changed', [first], change_attachment=True, expected=2)
    detached('detached-missing', [first], missing=True, expected=2)
    detached('detached-invalid-listed', [invalid], expected=2)
    detached('detached-same-key-not-two', [first, second], threshold=2, permitted=[other['pin']], expected=2)
    if args.receipt_runner:
        case = output / 'detached-valid'
        result = subprocess.run([str(args.receipt_runner.resolve()), str(case / 'policy'), str(case / 'module.wasm'),
                                 'matrix.app', str(case / 'signature-0.wsea')], timeout=30)
        if result.returncode:
            raise AssertionError('changed detached attachment retained an execution receipt')
        print('detached-receipt-change: rejected')


if __name__ == '__main__':
    main()
