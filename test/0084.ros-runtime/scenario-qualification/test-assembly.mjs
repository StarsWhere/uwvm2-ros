// A synthetic catalog and identities exercise assembly only; no owner, VM or ROS approval is created.
import assert from 'node:assert/strict';
import { createHash, randomUUID } from 'node:crypto';
import { cp, mkdir, mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { execFileSync } from 'node:child_process';
import { resolve } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const hub=resolve(process.argv[2]), signed=resolve(process.argv[3]), temporary=resolve(hub,'.tmp');
const keep=process.argv.includes('--keep'),lifecycle=process.argv.includes('--lifecycle');
await mkdir(temporary,{recursive:true});const scratch=await mkdtemp(resolve(temporary,'qualification-assembly-'));
const script=fileURLToPath(new URL('./assemble.mjs',import.meta.url));
const {createScenarioFixture}=await import(pathToFileURL(resolve(hub,'packages/contracts/test/scenario-fixture.mjs')).href);
const {createOfficialScenarioCatalog}=await import(pathToFileURL(resolve(hub,'packages/contracts/dist/domains/scenario-job.js')).href);
const sha=value=>createHash('sha256').update(value).digest('hex');
try {
  const sample=createScenarioFixture().officialJob.scenario;
  const {simulator,harness,runtime,deployer,fetch,guestImage,ddsSecurity,machine,controller}=sample;
  const names=lifecycle?['deployment-recovery','wasm-crash-isolation']:['permission-denial','message-surge','deployment','navigation-operation'];
  const tool={id:'synthetic-observer',version:'1',sha256:sha('synthetic-observer'),bytes:18};
  const catalog=createOfficialScenarioCatalog({simulator,harness,runtime,deployer,fetch,guestImage,ddsSecurity,machine,controller,
    rigs:names.map(scenarioId=>({scenarioId,tool}))},sha);
  const parameters={'permission-denial':[],'message-surge':[{name:'burstCount',value:3},{name:'maxDurationMs',value:20000}],
    deployment:[{name:'maxDurationMs',value:20000}],'navigation-operation':[{name:'maxDurationMs',value:30000}],
    'deployment-recovery':[{name:'maxDurationMs',value:300000}],'wasm-crash-isolation':[]};
  const identities={workspaceId:randomUUID(),projectId:randomUUID(),createdAt:new Date().toISOString(),region:'CN',scenarios:{}};
  for(const name of names) identities.scenarios[name]={resourceId:randomUUID(),resourceVersionId:randomUUID(),revision:1,
    repositoryId:randomUUID(),repositoryPath:'src/main.wasm',commit:'a'.repeat(64),runId:randomUUID(),attemptId:randomUUID(),leaseGeneration:1,
    fileIds:{defaults:randomUUID(),permissions:randomUUID(),target:randomUUID()},scenarioRevision:catalog.scenarios.find(row=>row.id===name).revision,
    seed:42,parameters:parameters[name]};
  const catalogPath=resolve(scratch,'synthetic-catalog.json'),idPath=resolve(scratch,'synthetic-owners.json'),output=resolve(scratch,'result');
  await writeFile(catalogPath,JSON.stringify(catalog));await writeFile(idPath,JSON.stringify(identities));
  const args=['--hub',hub,'--catalog',catalogPath,'--identities',idPath,'--signed',signed,'--output',output,
    ...(lifecycle?['--suite','lifecycle']:[])];
  execFileSync(process.execPath,[script,...args],{stdio:'pipe'});
  const result=JSON.parse(await readFile(resolve(output,'index.json'),'utf8'));assert.equal(result.scenarios.length,names.length);
  for(const name of names) {
    const dir=resolve(output,name), row=result.scenarios.find(item=>item.scenario===name), image=await readFile(resolve(dir,'objects/main'));
    const jobText=await readFile(resolve(dir,'job.json'),'utf8'), candidateText=await readFile(resolve(dir,'candidate.json'),'utf8');
    assert.equal(row.purpose,'test-only-pending-owner-admission-and-review');
    assert.equal(sha(jobText),row.jobSha256);assert.equal(sha(candidateText),row.candidateSha256);
    assert.equal(JSON.parse(jobText).production.modules[0].sha256,sha(image));
    const fetch=resolve(hub,'releases/wros-fetch-0.4.3-candidate-linux-x64-node24/wros-fetch.cjs');
    const exported=resolve(scratch,'fetch-'+name);
    const fetched=JSON.parse(execFileSync(process.execPath,[fetch,'candidate-export',resolve(dir,'fetch-input'),row.candidateSha256,row.jobSha256,exported],{encoding:'utf8'}));
    assert.equal(fetched.state,'complete');assert.equal(fetched.objects,4);
    const recommendations=await readFile(resolve(dir,'recommendations.xml'),'utf8');
    const nativeLock=await readFile(resolve(dir,'scenario.lock')),deployment=await readFile(resolve(dir,'deployment.xml'));
    assert.equal(sha(deployment),row.deploymentSha256);
    assert.equal(sha(nativeLock),row.nativeLockSha256);
    assert.ok(deployment.includes(`<lockfile file="scenario.lock" sha256="${sha(nativeLock)}" size="${nativeLock.length}" security-generation="1"/>`));
    for(const [file,bytes] of [[`objects/${sha(image)}`,image],['recommendations.xml',Buffer.from(recommendations)]])
      assert.ok(nativeLock.includes(`<object file="${file}" size="${bytes.length}" sha256="${sha(bytes)}"/>`));
    assert.ok(recommendations.includes('<interface name="permission.report" expose="hidden"/>'));
    const manifest=JSON.parse(await readFile(resolve(dir,'manifest.json'),'utf8'));
    if(lifecycle) {
      const recovery=name==='deployment-recovery';
      assert.deepEqual(manifest.permission_plan.modules[0].interfaces,recovery?[
        {interface:'wasip1',availability:'callable',operations:[{operation:'clock_time_get',resources:[]}]},
        {interface:'wasip1.clock',availability:'callable',operations:[{operation:'monotonic-clock',resources:[]}]},
      ]:[]);
      assert.deepEqual(WebAssembly.Module.imports(await WebAssembly.compile(image)),recovery?
        [{module:'wasi_snapshot_preview1',name:'clock_time_get',kind:'function'}]:[]);
      assert.equal(recommendations.includes('<interface name="wasip1.clock_time_get" expose="allow"/>'),recovery);
      assert.equal(recommendations.includes('<wasip1-clock name="monotonic-clock" access="allow"/>'),recovery);
      assert.ok(recommendations.includes('<interface name="abi" expose="hidden"/>'));
      assert.match(await readFile(resolve(dir,'deployment.xml'),'utf8'),new RegExp(`engine="${name==='wasm-crash-isolation'?'aot':'interpreter'}"`));
    } else {
      assert.ok(recommendations.includes('<interface name="type.describe" expose="allow"/>'));
      assert.ok(manifest.permission_plan.modules[0].interfaces.some(row=>row.interface==='ros'&&row.operations.some(item=>item.operation==='type.describe')));
      assert.ok(recommendations.includes('<local-resource type="clock.steady" alias="steady" operation="clock.read" access="allow"/>'));
    }
    if(name==='permission-denial') {
      assert.ok(recommendations.includes('alias="forbidden-challenge" operation="topic.open" access="deny"'));
      assert.ok(!JSON.parse(await readFile(resolve(dir,'communication-grants.json'),'utf8')).some(item=>item.alias==='forbidden-challenge'&&item.operation==='topic.open'));
    }
  }
  if(!lifecycle) {
    const fixture=fileURLToPath(new URL('./make-test-fixture.mjs',import.meta.url));
    const generate=limit=>execFileSync(process.execPath,[fixture,'--hub',hub,'--catalog',catalogPath,'--signed',signed,
      '--output',resolve(scratch,'navigation-'+limit),'--navigation-max-duration-ms',String(limit)],{stdio:'pipe'});
    generate(1000);
    const job=async name=>JSON.parse(await readFile(resolve(scratch,'navigation-1000','result',name,'job.json'),'utf8'));
    assert.deepEqual((await job('navigation-operation')).selection.parameters,[{name:'maxDurationMs',value:1000}]);
    assert.deepEqual((await job('deployment')).selection.parameters,[{name:'maxDurationMs',value:30000}]);
    assert.throws(()=>generate(999),/Scenario parameter is not allowed/);
  }
  const altered=resolve(scratch,'altered');await cp(signed,altered,{recursive:true});
  const path=resolve(altered,names[0],'bundle/main.wasm'), image=await readFile(path);image[image.length-1]^=1;await writeFile(path,image);
  const changed=args.map(value=>value===signed?altered:value===output?resolve(scratch,'rejected'):value);
  assert.throws(()=>execFileSync(process.execPath,[script,...changed],{stdio:'pipe'}));
  assert.throws(()=>execFileSync(process.execPath,[script,'--hub',hub,'--signed',signed,'--output',resolve(scratch,'missing-catalog')],{stdio:'pipe'}));
  console.log(`PASS ${names.length} synthetic ${lifecycle?'lifecycle':'communication'} assembly cases and actual offline wros-fetch exports, tampered signed module and required catalog`);
  if(keep)console.log('Development-only fixture:',scratch);
} finally { if(!keep)await rm(scratch,{recursive:true,force:true}); }
