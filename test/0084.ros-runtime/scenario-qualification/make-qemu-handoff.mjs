// Build a disposable test handoff from an actual deployer scenario-plan, never a production approval.
import { createHash } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import { copyFile, mkdir, readFile, writeFile } from 'node:fs/promises';
import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

const args=new Map();
for(let i=2;i<process.argv.length;i+=2) {
  if(!process.argv[i]?.startsWith('--') || !process.argv[i+1] || args.has(process.argv[i])) throw new Error('Expected distinct --name value pairs');
  args.set(process.argv[i],process.argv[i+1]);
}
for(const name of ['--hub','--fixture','--plan','--output']) if(!args.has(name)) throw new Error('Missing '+name);
if(args.size!==4) throw new Error('Unexpected argument');
const hub=resolve(args.get('--hub')), fixture=resolve(args.get('--fixture')), output=resolve(args.get('--output'));
const load=path=>import(pathToFileURL(resolve(hub,'packages/contracts/dist/domains',path)).href);
const {ScenarioJobSchema,ScenarioVmGuestInputSchema,scenarioJobCanonical}=await load('scenario-job.js');
const {ScenarioCandidateSchema,ScenarioCandidateExportResultSchema,scenarioCandidateCanonical,scenarioDdsEnvironmentCanonical,
  scenarioRigFactsCanonical,scenarioSrosTemplateCanonical,scenarioCommunicationGrantsCanonical,parseScenarioRigApproval}=await load('scenario-candidate.js');
const {scenarioProfileKey}=await load('scenario-rig.js');
const {assertVmRigApproval}=await import(pathToFileURL(resolve(hub,'apps/runner/dist/vm-authorize.js')).href);
const sha=value=>createHash('sha256').update(value).digest('hex');
const json=async file=>JSON.parse(await readFile(file,'utf8'));
const job=ScenarioJobSchema.parse(await json(resolve(fixture,'job.json')));
const lifecycle=['deployment-recovery','wasm-crash-isolation'].includes(job.selection.scenarioId);
const candidate=ScenarioCandidateSchema.parse(await json(resolve(fixture,'candidate.json')));
const binding=await json(resolve(fixture,'bindings.json'));
const xml=await readFile(resolve(fixture,'deployment.xml')), recommendations=await readFile(resolve(fixture,'recommendations.xml'));
const nativeLock=await readFile(resolve(fixture,'scenario.lock'));
if(sha(nativeLock)!==binding.nativeLockSha256)
  throw new Error('Native offline lock differs from the frozen deployment');
if(binding.purpose!=='test-only-pending-owner-admission-and-review' ||
   !['deployment','permission-denial','message-surge','navigation-operation','deployment-recovery','wasm-crash-isolation'].includes(job.selection.scenarioId) ||
   Date.parse(binding.signatureNotAfter)<=Date.now() || sha(scenarioJobCanonical(job))!==binding.jobSha256 ||
   sha(scenarioCandidateCanonical(candidate))!==binding.candidateSha256 ||
   sha(scenarioJobCanonical(candidate.job))!==binding.jobSha256 || candidate.jobSha256!==binding.jobSha256 ||
   sha(xml)!==binding.deploymentSha256 || sha(recommendations)!==binding.recommendationsSha256)
  throw new Error('Frozen fixture differs or its test signature expired');
const wanted=['DEPLOYMENT','RIG','REVIEW_BINDING','EFFECTIVE_POLICY','MODULE_FACTS','DRIVER_FACTS',...(!lifecycle?['SROS_TEMPLATE','COMMUNICATION_GRANTS']:[])];
const allLines=(await readFile(resolve(args.get('--plan')),'utf8')).replaceAll('\r','').split('\n');
const exits=allLines.filter(line=>line.startsWith('P3_TEST_EXIT='));
if(exits.length!==1||exits[0]!=='P3_TEST_EXIT=0') throw new Error('QEMU preflight did not finish successfully');
let lines=allLines;
if(allLines.some(line=>line.startsWith('P3_SCENARIO_BEGIN='))) {
  const begin='P3_SCENARIO_BEGIN='+job.selection.scenarioId, end='P3_SCENARIO_END='+job.selection.scenarioId;
  if(allLines.filter(line=>line===begin).length!==1 || allLines.filter(line=>line===end).length!==1 || allLines.indexOf(end)<=allLines.indexOf(begin))
    throw new Error('Missing or ambiguous QEMU scenario boundary');
  for(const [key,expected] of [['RUNTIME',job.scenario.runtime.sha256],['DEPLOYER',job.scenario.deployer.sha256]]) {
    const matches=allLines.filter(line=>line.startsWith('P3_PLAN_'+key+'_SHA256='));
    if(matches.length!==1 || matches[0].split('=')[1]!==expected) throw new Error('QEMU plan executable differs: '+key);
  }
  lines=allLines.slice(allLines.indexOf(begin)+1,allLines.indexOf(end));
}
const facts={};
for(const name of wanted) {
  const matches=lines.filter(line=>line.startsWith('SCENARIO_'+name+'_SHA256='));
  if(matches.length!==1 || !/^[a-f0-9]{64}$/.test(matches[0].split('=')[1])) throw new Error('Missing or ambiguous real plan fact: '+name);
  facts[name]=matches[0].split('=')[1];
}
const scope={runId:candidate.runId,attemptId:candidate.attemptId,leaseGeneration:candidate.leaseGeneration,candidateSha256:binding.candidateSha256};
const modules=job.production.modules.map((item,index)=>({role:index?'library':'main',moduleId:item.signedModuleId,sha256:item.sha256})),drivers=[];
if(job.test.objects.some(item=>item.type==='driver') || facts.DEPLOYMENT!==sha(xml) || facts.RIG!==job.scenario.rig?.sha256 ||
   (!lifecycle && (facts.SROS_TEMPLATE!==sha(scenarioSrosTemplateCanonical(job.selection.scenarioId)) ||
   facts.COMMUNICATION_GRANTS!==sha(scenarioCommunicationGrantsCanonical(job)))) ||
   facts.MODULE_FACTS!==sha(scenarioRigFactsCanonical(modules)) || facts.DRIVER_FACTS!==sha(scenarioRigFactsCanonical(drivers)))
  throw new Error('Observed plan does not match the frozen candidate');
if(lifecycle && lines.some(line=>/^SCENARIO_(SROS_TEMPLATE|COMMUNICATION_GRANTS)_SHA256=/.test(line)))
  throw new Error('Non-DDS plan unexpectedly emitted DDS facts');
const dds=lifecycle?{enabled:false}:{enabled:true,domainId:parseInt(scope.attemptId.slice(0,2),16)%100+1,enclave:'/wros/application',
  keystore:'/run/wros/dds/app',policySha256:job.scenario.ddsSecurity.sha256,securityEnable:'true',strategy:'Enforce'};
const approval=parseScenarioRigApproval({schema:'wros.scenario-rig-approval.v2',...scope,jobSha256:binding.jobSha256,
  planSha256:job.test.permissionsSha256,closureSha256:sha(JSON.stringify(job.test)),deploymentSha256:facts.DEPLOYMENT,
  reviewBindingSha256:facts.REVIEW_BINDING,moduleSha256:modules[0].sha256,profile:'official-rig',caseId:job.selection.scenarioId,
  guestImageSha256:job.scenario.guestImage.sha256,rigSha256:facts.RIG,ddsEnvironmentSha256:sha(scenarioDdsEnvironmentCanonical(dds)),
  ...(!lifecycle?{srosTemplateSha256:facts.SROS_TEMPLATE,communicationGrantsSha256:facts.COMMUNICATION_GRANTS}:{}),
  productionPermissionsSha256:job.production.permissionsSha256,effectivePolicySha256:facts.EFFECTIVE_POLICY,
  moduleFactsSha256:facts.MODULE_FACTS,driverFactsSha256:facts.DRIVER_FACTS,modules,drivers,
  virtualDeviceTypes:['virtio-blk','virtio-serial'],recommendationsSha256:sha(recommendations),nativeLockSha256:sha(nativeLock),manifestSha256:job.production.manifestSha256},sha);
assertVmRigApproval(job,approval,scope,approval.virtualDeviceTypes);
const guest=ScenarioVmGuestInputSchema.parse({schema:'wros.scenario-vm-guest-input.v1',...scope,jobSha256:binding.jobSha256,job});
const modelPath=job.selection.scenarioId==='navigation-operation'?'apps/runner/scenarios/official/navigation-v2.sdf':'apps/runner/scenarios/official/bench-v1.sdf';
const assets=[{path:modelPath,spec:job.scenario.model},
  {path:'deploy/scenario-vm/sros-reference.policy.xml',spec:job.scenario.ddsSecurity}];
for(const asset of assets) {
  const bytes=await readFile(resolve(hub,asset.path));
  if(bytes.length!==asset.spec.bytes || sha(bytes)!==asset.spec.sha256) throw new Error('Scenario asset differs: '+asset.path);
}
await mkdir(output,{recursive:false});
const input=resolve(output,'input');
const fetch=resolve(hub,'releases/wros-fetch-0.4.3-candidate-linux-x64-node24/wros-fetch.cjs');
const exported=ScenarioCandidateExportResultSchema.parse(JSON.parse(execFileSync(process.execPath,[fetch,'candidate-export',
  resolve(fixture,'fetch-input'),scope.candidateSha256,binding.jobSha256,input],{encoding:'utf8'})));
if(exported.state!=='complete' || exported.candidateSha256!==scope.candidateSha256 || exported.jobSha256!==binding.jobSha256 ||
   exported.objects!==job.production.objects.length) throw new Error('Actual candidate export differs');
for(const asset of assets) await copyFile(resolve(hub,asset.path),resolve(input,'objects','sha256',asset.spec.sha256));
const key=scenarioProfileKey(job,sha),profile=resolve(input,'profiles',key);
await mkdir(profile,{recursive:true});
await writeFile(resolve(profile,'deployment.xml'),xml);await writeFile(resolve(profile,'recommendations.xml'),recommendations);
await writeFile(resolve(profile,'scenario.lock'),nativeLock);
await writeFile(resolve(input,'job.json'),JSON.stringify(guest));
await writeFile(resolve(output,'job.json'),JSON.stringify(job));await writeFile(resolve(output,'candidate.json'),scenarioCandidateCanonical(candidate));
await writeFile(resolve(output,'approval.json'),JSON.stringify(approval));
console.log(JSON.stringify({purpose:'qualification-only',jobSha256:binding.jobSha256,candidateSha256:scope.candidateSha256,profileKey:key,
  runId:scope.runId,attemptId:scope.attemptId,leaseGeneration:scope.leaseGeneration,reviewBindingSha256:facts.REVIEW_BINDING}));
