// Negative controls use a real successful plan and never sign a deployment permit.
import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const [hubArg,fixtureArg,planArg]=process.argv.slice(2);
if(!hubArg||!fixtureArg||!planArg) throw new Error('Expected hub, frozen fixture and actual successful plan');
const hub=resolve(hubArg),fixture=resolve(fixtureArg),plan=await readFile(resolve(planArg),'utf8');
const {selection}=JSON.parse(await readFile(resolve(fixture,'job.json'),'utf8'));
// A multi-case serial log starts with deployment, even when testing navigation.
const start=plan.includes('P3_SCENARIO_BEGIN=')?plan.indexOf('P3_SCENARIO_BEGIN='+selection.scenarioId):0;
assert.ok(start>=0,'the plan must include the selected scenario');
const replaceFact=(pattern,replacement)=>plan.slice(0,start)+plan.slice(start).replace(pattern,replacement);
const temp=await mkdtemp(resolve(hub,'.tmp','qualification-handoff-test-'));
const script=fileURLToPath(new URL('./make-qemu-handoff.mjs',import.meta.url));
try {
  const cases=[
    ['foreign-rig',replaceFact(/(SCENARIO_RIG_SHA256=)[a-f0-9]{64}/,'$1'+'0'.repeat(64)),/Observed plan does not match/],
    ['duplicate-rig',replaceFact(/(SCENARIO_RIG_SHA256=[a-f0-9]{64})/,'$1\n$1'),/Missing or ambiguous real plan fact/],
    ['failed-vm',plan.replace('P3_TEST_EXIT=0','P3_TEST_EXIT=1'),/QEMU preflight did not finish successfully/],
    ['conflicting-vm-exit',plan+'\nP3_TEST_EXIT=1\n',/QEMU preflight did not finish successfully/],
  ];
  if(plan.includes('P3_SCENARIO_BEGIN=')) cases.push(['foreign-runtime',
    plan.replace(/(P3_PLAN_RUNTIME_SHA256=)[a-f0-9]{64}/,'$1'+'0'.repeat(64)),/QEMU plan executable differs: RUNTIME/]);
  for(const [name,changed,reason] of cases) {
    assert.notEqual(changed,plan,'the negative control must alter the supplied plan');
    const file=resolve(temp,name+'.log');await writeFile(file,changed);
    const result=spawnSync(process.execPath,[script,'--hub',hub,'--fixture',fixture,'--plan',file,'--output',resolve(temp,name)],{encoding:'utf8'});
    assert.equal(result.error,undefined,name+' must run the handoff generator');
    assert.notEqual(result.status,0,name+' must be rejected');
    assert.match(result.stderr,reason,name+' must be rejected for the intended reason');
  }
  console.log('PASS rejected substituted or duplicate plan facts, unsuccessful QEMU preflight and foreign runtime');
} finally { await rm(temp,{recursive:true,force:true}); }
