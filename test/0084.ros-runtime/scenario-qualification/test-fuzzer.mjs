// Runs the exact pinned fixed-check tool against the signed fixtures; no guest execution.
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { openSync, closeSync } from 'node:fs';
import { copyFile, mkdir, mkdtemp, readFile, rm } from 'node:fs/promises';
import { spawnSync } from 'node:child_process';
import { resolve } from 'node:path';

const hub=resolve(process.argv[2]), signed=resolve(process.argv[3]), tool=resolve(process.argv[4]), root=resolve(hub,'.tmp');
await mkdir(root,{recursive:true});const temporary=await mkdtemp(resolve(root,'qualification-fuzzer-'));
const worker=resolve(hub,'apps/runner/dist/guest-fuzzer-wasi.js');
const manifest=JSON.parse(await readFile(resolve(signed,'manifest.json'),'utf8'));
const fd=openSync(tool,'r');
try {
  await copyFile(resolve(hub,'apps/runner/scenarios/official/wasm-replay-v1.json'),resolve(temporary,'reference.json'));
  await copyFile(resolve(hub,'apps/runner/scenarios/official/wasm-replay-v1.wasm'),resolve(temporary,'reference.wasm'));
  const run=(action,hash)=>{
    const child=spawnSync(process.execPath,['--no-warnings',worker,action,temporary,...(hash?[hash]:[])],
      {encoding:'utf8',stdio:['ignore','pipe','pipe','ignore',fd],timeout:30000});
    assert.equal(child.status,0,child.stderr);return child.stdout.trim();
  };
  assert.match(run('replay'),/^100% byte replay: [a-f0-9]{64}$/);
  for(const [name,row] of Object.entries(manifest.scenarios)) {
    const image=await readFile(resolve(signed,name,'bundle/main.wasm'));
    const hash=createHash('sha256').update(image).digest('hex');assert.equal(hash,row.signedSha256);
    await copyFile(resolve(signed,name,'bundle/main.wasm'),resolve(temporary,hash+'.wasm'));
    assert.equal(run('validate',hash),'valid: /input/'+hash+'.wasm');
    console.log('PASS fixed Wasm validation:',name);
  }
} finally { closeSync(fd);await rm(temporary,{recursive:true,force:true}); }
