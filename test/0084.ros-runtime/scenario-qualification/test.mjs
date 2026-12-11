// Exercises the compiled guests against a bounded mock of the native ABI.
// This verifies their requests and message handling, not ROS or VM isolation.
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFile } from 'node:fs/promises';
import { fileURLToPath } from 'node:url';
import { resolve } from 'node:path';

const directory = resolve(process.argv[2] ?? '.');
const manifest = JSON.parse(await readFile(resolve(directory, 'manifest.json'), 'utf8'));
const hash = bytes => createHash('sha256').update(bytes).digest('hex');
assert.equal(manifest.sourceSha256,hash(await readFile(fileURLToPath(new URL('./guest.c',import.meta.url)))));
assert.equal(manifest.builderSha256,hash(await readFile(fileURLToPath(new URL('./build.py',import.meta.url)))));
const word = value => { const b=Buffer.alloc(8); b.writeBigUInt64LE(BigInt(value)); return b; };
const field = bytes => Buffer.concat([word(bytes.length), bytes]);
const text = value => field(Buffer.from(value));
const profile = name => Buffer.concat([text(name), field(Buffer.alloc(32, 0x72))]);
const cdrUint = value => Buffer.concat([Buffer.from([0,1,0,0]),word(value)]);
const cdrPoint = x => { const b=Buffer.alloc(28); b[1]=1; b.writeDoubleLE(x,4); return b; };
const expected = {
  'permission-denial': [
    ['control','sros-type-string','/wasmros_qualification/control','std_msgs/msg/String','subscription','scene-canonical'],
    ['forbidden-challenge','sros-type-string','/wasmros_qualification/challenge','std_msgs/msg/String','subscription','scene-canonical'],
  ],
  'message-surge': [
    ['burst-in','sros-type-uint64','/wros/test/challenge','std_msgs/msg/UInt64','subscription','cdr'],
    ['burst-ack','sros-type-uint64','/wros/test/ack','std_msgs/msg/UInt64','publisher','cdr'],
  ],
  deployment: [
    ['ready-challenge','sros-type-uint64','/wros/test/ready/challenge','std_msgs/msg/UInt64','subscription','cdr'],
    ['ready-ack','sros-type-uint64','/wros/test/ready/ack','std_msgs/msg/UInt64','publisher','cdr'],
  ],
  'navigation-operation': [
    ['goal','sros-type-point','/wros/test/goal','geometry_msgs/msg/Point','subscription','cdr'],
    ['position','sros-type-point','/wros/test/position','geometry_msgs/msg/Point','subscription','cdr'],
    ['velocity','sros-type-twist','/wros/test/cmd_vel','geometry_msgs/msg/Twist','publisher','cdr'],
  ],
};
class Reader {
  constructor(bytes) { this.bytes=bytes; this.at=0; }
  word() { assert.ok(this.at+8<=this.bytes.length); const n=this.bytes.readBigUInt64LE(this.at); this.at+=8; return n; }
  field() { const n=Number(this.word()); assert.ok(this.at+n<=this.bytes.length); const b=this.bytes.subarray(this.at,this.at+n); this.at+=n; return b; }
  text() { return this.field().toString('utf8'); }
  profile(name) { assert.equal(this.text(),name); assert.deepEqual(this.field(),Buffer.alloc(32,0x72)); }
  done() { assert.equal(this.at,this.bytes.length); }
}
const stop = Symbol('enough observations');

async function exercise(name, denialWorks=true, correlation=0, badReceipt='') {
  const data=await readFile(resolve(directory,name+'.wasm'));
  assert.equal(hash(data),manifest.artifacts[name].sha256);
  assert.equal(data.length,manifest.artifacts[name].bytes);
  const module=await WebAssembly.compile(data);
  const allowed=new Set(['abi','capability.open','clock.create','clock.read','context.open','node.open',
    'topic.open','communication.profile.describe','communication.open.take','topic.reserve','topic.acknowledge','topic.publish']);
  for (const item of WebAssembly.Module.imports(module)) {
    assert.equal(item.module,'uwvm_ros_v2'); assert.equal(item.kind,'function'); assert.ok(allowed.has(item.name));
  }
  assert.deepEqual(WebAssembly.Module.exports(module).map(item=>item.name).sort(),['_start','memory']);
  const caps=new Map(), requests=new Map(), endpoints=new Map(), opened=new Set(), acknowledgements=[], published=[];
  const reserveRetries=new Map(), acknowledgeRetries=new Set(), acknowledgedSequences=new Map();
  const pendingOpens=new Map();
  function retryOpen(cap, request) {
    if (!pendingOpens.has(cap)) {
      pendingOpens.set(cap,Buffer.from(request.bytes));
      return true;
    }
    assert.deepEqual(request.bytes,pendingOpens.get(cap));
    pendingOpens.delete(cap);
    return false;
  }
  const polledSubscriptions=new Set();
  const queues={control:[field(Buffer.from('random-control-fixture'))], 'burst-in':[cdrUint(7101),cdrUint(7102),cdrUint(7103)],
    'ready-challenge':[cdrUint(9911)], goal:[cdrPoint(1)], position:[cdrPoint(0),cdrPoint(0.95)]};
  const checks={denied:false, ticks:0}; let next=100n, instance;
  const memory=()=>instance.exports.memory.buffer;
  const bytes=(address,n)=>Buffer.from(new Uint8Array(memory(),Number(address),Number(n)));
  const put=(address,b)=>new Uint8Array(memory(),Number(address),b.length).set(b);
  const put64=(address,n)=>new DataView(memory()).setBigUint64(Number(address),BigInt(n),true);
  const read64=(address)=>new DataView(memory()).getBigUint64(Number(address),true);
  const nameOf=id=>{const value=caps.get(id);assert.ok(value);return value;};
  const complete=()=> name==='permission-denial' ? checks.denied && acknowledgements.length===1 :
    name==='message-surge' ? published.length===3 : name==='deployment' ? published.length===1 : published.length===2;
  const out=(data,address,capacity,actual)=>{ assert.ok(BigInt(data.length)<=capacity); put(address,data);put64(actual,data.length);return 0; };
  const receipt=kind=>Buffer.concat([word(123),text(badReceipt===kind?'outcome_unknown':'admitted'),
    text(badReceipt===kind?'unknown':'locally_accepted'),word(1),text(badReceipt===kind?'outcome.unknown':'none')]);
  const invoke=(handler)=>(cap,memoryIndex,request,size,destination,capacity,actual)=>{
    assert.equal(memoryIndex,0); return handler(cap,new Reader(bytes(request,size)),destination,capacity,actual);
  };
  const imports={
    abi:()=>2,
    'capability.open':(memoryIndex,address,size,destination)=>{
      assert.equal(memoryIndex,0); const alias=bytes(address,size).toString('utf8');
      const permitted=new Set(['steady','sros-context','sros-node',...expected[name].flatMap(item=>item.slice(0,2))]);
      assert.ok(permitted.has(alias),alias); assert.ok(!opened.has(alias),'duplicate capability '+alias); opened.add(alias);
      const id=next++;caps.set(id,alias);put64(destination,id);return 0;
    },
    'clock.create':invoke((cap,r,d,c,a)=>{assert.equal(nameOf(cap),'steady');assert.equal(r.word(),0n);r.done();return out(word(900),d,c,a);}),
    'clock.read':invoke((cap,r,d,c,a)=>{
      assert.equal(nameOf(cap),'steady');assert.equal(r.word(),900n);r.done();
      if (complete()) throw stop; checks.ticks++; assert.ok(checks.ticks<500,'fixture made no progress');
      return out(Buffer.concat([word(checks.ticks*5000000),Buffer.alloc(24)]),d,c,a);
    }),
    'communication.profile.describe':invoke((cap,r,d,c,a)=>{r.done();return out(profile(nameOf(cap)),d,c,a);}),
    'context.open':invoke((cap,r,d,c,a)=>{assert.equal(nameOf(cap),'sros-context');r.profile('sros-context');r.done();return out(word(901),d,c,a);}),
    'node.open':invoke((cap,r,d,c,a)=>{
      if (retryOpen(cap,r)) return 11;
      assert.equal(nameOf(cap),'sros-node');assert.equal(nameOf(r.word()),'sros-context');assert.equal(r.word(),901n);
      r.profile('sros-node');assert.equal(r.word(),1n);assert.ok(r.word()>0n);r.done();
      const id=next++;requests.set(id,{kind:1,endpoint:902n,polled:0});const b=Buffer.alloc(48);b.writeBigUInt64LE(id,8);return out(b,d,c,a);
    }),
    'communication.open.take':invoke((cap,r,d,c,a)=>{
      nameOf(cap);const request=requests.get(r.word());r.done();assert.ok(request);
      if (request.polled++===0) return 11;
      const b=Buffer.alloc(64);b.writeBigUInt64LE(BigInt(request.kind),48);b.writeBigUInt64LE(request.endpoint,56);return out(b,d,c,a);
    }),
    'topic.open':invoke((cap,r,d,c,a)=>{
      if (retryOpen(cap,r)) return 11;
      const alias=nameOf(cap), spec=expected[name].find(item=>item[0]===alias);assert.ok(spec);
      assert.equal(nameOf(r.word()),'sros-node');assert.equal(r.word(),902n);assert.equal(r.word(),1n);
      assert.equal(nameOf(r.word()),spec[1]);r.profile(alias);assert.equal(r.text(),spec[2]);assert.equal(r.text(),spec[3]);
      assert.equal(r.text(),spec[4]);assert.equal(r.word(),1n);assert.ok(r.word()>0n);r.done();
      if (alias==='forbidden-challenge' && denialWorks) { checks.denied=true;return 13; }
      const id=next++, endpoint=next++; requests.set(id,{kind:2,endpoint,polled:0}); endpoints.set(endpoint,spec);
      const b=Buffer.alloc(48);b.writeBigUInt64LE(id,8);return out(b,d,c,a);
    }),
    'topic.reserve':invoke((cap,r,d,c,a)=>{
      const endpoint=r.word(),spec=endpoints.get(endpoint);assert.ok(spec);assert.equal(nameOf(cap),spec[0]);const deadline=r.word();assert.ok(deadline>0n);r.done();
      polledSubscriptions.add(spec[0]);
      if (queues[spec[0]]?.length && !reserveRetries.has(endpoint)) { reserveRetries.set(endpoint,deadline); return 11; }
      // A pending goal must not monopolize the loop while position is ready.
      if (name==='navigation-operation' && spec[0]==='goal' && !polledSubscriptions.has('position')) return 11;
      if (reserveRetries.has(endpoint)) { assert.equal(reserveRetries.get(endpoint),deadline);reserveRetries.delete(endpoint); }
      const payload=queues[spec[0]]?.shift(); if (!payload) return 110;
      const refs=[endpoint,801n,802n,803n];
      const result=Buffer.concat([...refs.map(word),Buffer.alloc(32),word(0),word(0),word(0),word(0),word(correlation),
        text('topic.message'),text(spec[3]),text(spec[5]),field(payload)]);
      return out(result,d,c,a);
    }),
    'topic.acknowledge':invoke((cap,r,d,c,a)=>{
      const endpoint=r.word(),spec=endpoints.get(endpoint);assert.ok(spec);assert.equal(nameOf(cap),spec[0]);
      const sequence=r.word();assert.equal(sequence,BigInt((acknowledgedSequences.get(endpoint)??0)+1));
      assert.deepEqual([r.word(),r.word(),r.word(),r.word()],[endpoint,801n,802n,803n]);r.done();
      if (!acknowledgeRetries.has(endpoint)) { acknowledgeRetries.add(endpoint);return 11; }
      acknowledgeRetries.delete(endpoint);acknowledgedSequences.set(endpoint,Number(sequence));acknowledgements.push(spec[0]);return out(receipt('ack'),d,c,a);
    }),
    'topic.publish':invoke((cap,r,d,c,a)=>{
      const endpoint=r.word(),spec=endpoints.get(endpoint);assert.ok(spec);assert.equal(nameOf(cap),spec[0]);
      assert.equal(r.word(),BigInt(published.length+1));assert.equal(r.word(),endpoint);
      assert.equal(r.text(),spec[3]);assert.equal(r.text(),spec[5]);const data=r.field();assert.ok(r.word()>0n);r.done();
      if (name==='message-surge') assert.deepEqual(data,cdrUint(7101+published.length));
      if (name==='deployment') assert.deepEqual(data,cdrUint(9911));
      if (name==='navigation-operation') {
        assert.equal(data.length,52);assert.deepEqual(data.subarray(0,4),Buffer.from([0,1,0,0]));
        assert.equal(data.readDoubleLE(4),published.length===0 ? 0.3 : 0);
        assert.ok(data.subarray(12).every(byte=>byte===0));
      }
      published.push(data);return out(receipt('publish'),d,c,a);
    }),
  };
  instance=await WebAssembly.instantiate(module,{uwvm_ros_v2:imports});
  try { instance.exports._start(); assert.fail('guest stopped before its observer'); }
  catch (error) { if (error!==stop) throw error; }
  assert.ok(complete());
  return checks;
}

for (const name of Object.keys(expected)) {
  await exercise(name);
  console.log('PASS compiled ABI fixture:',name);
}
await assert.rejects(exercise('permission-denial',false),WebAssembly.RuntimeError);
console.log('PASS permission fixture rejects an allowed forbidden topic');
await assert.rejects(exercise('permission-denial',true,1),WebAssembly.RuntimeError);
console.log('PASS topic fixture rejects a nonzero correlation');
await assert.rejects(exercise('permission-denial',true,0,'ack'),WebAssembly.RuntimeError);
await assert.rejects(exercise('deployment',true,0,'publish'),WebAssembly.RuntimeError);
console.log('PASS unknown acknowledgement and publication receipts fail closed');
