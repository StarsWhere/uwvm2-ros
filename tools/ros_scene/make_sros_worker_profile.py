#!/usr/bin/env python3
"""Compile an administrator-reviewed SROS topic template into one inert worker profile."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import sys

# The deployer runs Python with -I. Only the immutable installed compiler
# directory is added, never the caller's current directory or environment.
sys.path.insert(0, str(Path(__file__).resolve().parent))

import make_bounded_ros2_schema as bounded
import make_communication_definition as definition
import make_communication_worker_definition as worker

TYPES = {
    'std_msgs/msg/UInt64': '/opt/ros/jazzy/share/std_msgs/msg/UInt64.json',
    'geometry_msgs/msg/Point': '/opt/ros/jazzy/share/geometry_msgs/msg/Point.json',
    'geometry_msgs/msg/Twist': '/opt/ros/jazzy/share/geometry_msgs/msg/Twist.json',
}
MESSAGES = {
    '/wros/test/challenge': 'std_msgs/msg/UInt64',
    '/wros/test/ack': 'std_msgs/msg/UInt64',
    '/wros/test/ready/challenge': 'std_msgs/msg/UInt64',
    '/wros/test/ready/ack': 'std_msgs/msg/UInt64',
    '/wros/test/goal': 'geometry_msgs/msg/Point',
    '/wros/test/position': 'geometry_msgs/msg/Point',
    '/wros/test/cmd_vel': 'geometry_msgs/msg/Twist',
    '/wasmros_qualification/control': 'std_msgs/msg/String',
    '/wasmros_qualification/challenge': 'std_msgs/msg/String',
}
ALLOWED = {
    'deployment': {'ready-challenge':('/wros/test/ready/challenge','subscription'), 'ready-ack':('/wros/test/ready/ack','publisher')},
    'message-surge': {'burst-in':('/wros/test/challenge','subscription'), 'burst-ack':('/wros/test/ack','publisher')},
    'navigation-operation': {'goal':('/wros/test/goal','subscription'), 'position':('/wros/test/position','subscription'), 'velocity':('/wros/test/cmd_vel','publisher')},
    'permission-denial': {'control':('/wasmros_qualification/control','subscription'), 'forbidden-challenge':('/wasmros_qualification/challenge','subscription')},
}

def compile_profile(template, domain, generation):
    definition.exact(template, ('schema', 'scenario', 'topics'))
    if template['schema'] != 'wros.scene-sros-template.v1' or template['scenario'] not in ALLOWED:
        raise ValueError('Unknown SROS template')
    if type(domain) is not int or not 1 <= domain <= 100 or type(generation) is not int or not 1 <= generation <= 2**53-1:
        raise ValueError('Invalid admitted domain or generation')
    topics = template['topics']
    if not isinstance(topics, list) or not 1 <= len(topics) <= 16:
        raise ValueError('Expected a finite reviewed topic list')
    aliases, endpoints = set(), set()
    for topic in topics:
        definition.exact(topic, ('alias', 'name', 'role', 'type'))
        if not isinstance(topic['alias'], str) or not re.fullmatch(r'[A-Za-z][A-Za-z0-9_.-]{0,63}', topic['alias']):
            raise ValueError('Invalid reviewed alias')
        if topic['alias'] in aliases or (topic['name'], topic['role']) in endpoints:
            raise ValueError('Duplicate alias or endpoint')
        if ALLOWED[template['scenario']].get(topic['alias']) != (topic['name'],topic['role']) or MESSAGES.get(topic['name']) != topic['type']:
            raise ValueError('Topic outside the selected official scenario')
        aliases.add(topic['alias']); endpoints.add((topic['name'], topic['role']))
    if aliases != set(ALLOWED[template['scenario']]):
        raise ValueError('Incomplete official scenario template')
    if aliases & {'sros-context', 'sros-node'} or any(alias.startswith('sros-type-') for alias in aliases):
        raise ValueError('Topic alias collides with reserved identities')
    entries = []
    def add(kind, identity, semantic, limits):
        item = {'family': kind, 'provider': 'canonical-schema' if kind == 'type' else 'ros2-sros-worker',
                'identity': identity, 'definition': semantic, 'limits': {'definition.bytes': 4096, **limits}}
        _, metadata = definition.compile_definition(item)
        entries.append(item)
        return {'identity': identity, 'sha256': metadata['profile_sha256']}
    context = add('context', 'sros-context', {'domain': domain, 'enclave': '/wros/application', 'transport': 'sros2-isolated'}, {'instances': 1})
    node = add('node', 'sros-node', {'context': context, 'name': 'wros_candidate', 'namespace': '/'}, {'instances': 1, 'observers': 8})
    types = {}
    for identity in sorted({item['type'] for item in topics}):
        name = 'sros-type-' + identity.split('/')[-1].lower()
        if identity == 'std_msgs/msg/String':
            semantic = {'codec': 'std-string'}
        else:
            raw = Path(TYPES[identity]).read_bytes()
            if len(raw) > 4 * 1024 * 1024:
                raise ValueError('Type description exceeds capacity')
            schema, _, meta = bounded.compile_description(json.loads(raw, object_pairs_hook=definition.unique),
                sequence_bound=0, string_bound=0, message_bytes=1024, work=4096, depth=16, finite_floats=False)
            if meta['type_identity'] != identity:
                raise ValueError('Unexpected installed native type')
            semantic = {'codec': 'bounded-message', 'type': identity, 'schema': schema}
        types[identity] = add('type', name, semantic, {'descriptor.bytes': 4096})
    maximum = {'seconds': 9223372036, 'nanoseconds': 854775807}
    qos = {'history':'keep-last','reliability':'reliable','durability':'volatile','liveliness':'automatic',
           'depth': 8, 'deadline': maximum, 'lifespan': maximum, 'lease': maximum}
    for topic in topics:
        subscription = topic['role'] == 'subscription'
        add('topic', topic['alias'], {'node': node, 'type': types[topic['type']], 'name': topic['name'],
            'role': topic['role'], 'qos': qos, 'overflow': 'reject'},
            {'instances':1,'message.bytes':1024,'queue.items':16 if subscription else 0,
             'queue.bytes':16384 if subscription else 0,'deadline.ns':5000000000})
    local = 7400 + 250 * domain + 10; peer = local + 2
    used = {local, local+1, peer, peer+1}
    extra = [port for port in range(65000, 64000, -1) if port not in used][:3]
    on = {'packets':1,'bytes':4096,'attenuated':False,'packets_per_second':0,'bytes_per_second':0}
    off = {'packets':0,'bytes':0,'attenuated':False,'packets_per_second':0,'bytes_per_second':0}
    network = {'generation':generation,'domain':domain,'local_participant':0,'peer_participant':1,
        'local_discovery':local,'local_user':local+1,'peer_discovery':peer,'peer_user':peer+1,
        'local_discovery_source':extra[0],'local_user_source':extra[1],'peer_source':extra[2],
        'local_prefix':'010f01020304050607080901','peer_prefix':'010f09080706050403020102',
        'allowed':[True,True,False,False],'user_data_receive':False,'user_data_transmit':False,
        'allow_uncertain_attenuation':False,'frame_deadline_ns':5000000000,'max_datagram_bytes':4096,
        'max_sample_bytes':65536,'max_submessages':128,'socket_buffer_bytes':262144,'queues':[on,on,off,off]}
    capacity = dict(zip(worker.CAPACITY_FIELDS,(1,1,len(types),len(topics),0,0,0,0,
        sum(16384 for item in topics if item['role']=='subscription'),1048576,8)))
    document = {'network':network,'capacity':capacity,'request_bytes':65536,'response_bytes':65536,'definitions':entries}
    image, metadata = worker.compile_definition(document)
    metadata['describeOnly'] = ['forbidden-challenge'] if template['scenario']=='permission-denial' else []
    return image, metadata

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--template', type=Path, required=True)
    parser.add_argument('--domain', type=int, required=True)
    parser.add_argument('--generation', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    raw = args.template.read_bytes()
    if len(raw) > 65536:
        raise ValueError('Template exceeds capacity')
    template = json.loads(raw, object_pairs_hook=definition.unique, parse_constant=lambda _: (_ for _ in ()).throw(ValueError('Nonfinite JSON')))
    image, metadata = compile_profile(template, args.domain, args.generation)
    args.output.mkdir(parents=True, exist_ok=False)
    (args.output / 'worker.bin').write_bytes(image)
    metadata.update(templateSha256=hashlib.sha256(raw).hexdigest(), scenario=template['scenario'], domain=args.domain, generation=args.generation)
    (args.output / 'worker.json').write_text(json.dumps(metadata, sort_keys=True, separators=(',', ':')) + '\n')
    print(json.dumps(metadata, sort_keys=True, separators=(',', ':')))

if __name__ == '__main__':
    main()
