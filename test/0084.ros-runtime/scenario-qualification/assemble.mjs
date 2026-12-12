// Assemble test-only candidates from a supplied catalog and real owner IDs.
// This creates proposals, never a deployer approval or an execution permit.
import { createHash } from 'node:crypto';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

const args=new Map();
for(let i=2;i<process.argv.length;i+=2) {
  if(!process.argv[i]?.startsWith('--') || !process.argv[i+1] || args.has(process.argv[i])) throw new Error('Expected distinct --name value pairs');
  args.set(process.argv[i],process.argv[i+1]);
}
for(const name of ['--hub','--catalog','--identities','--signed','--output']) if(!args.has(name)) throw new Error('Missing '+name);
if([...args.keys()].some(name=>!['--hub','--catalog','--identities','--signed','--output','--suite'].includes(name))) throw new Error('Unexpected argument');
const hub=resolve(args.get('--hub')), signed=resolve(args.get('--signed')), output=resolve(args.get('--output'));
const load=path=>import(pathToFileURL(resolve(hub,'packages/contracts/dist/domains',path)).href);
const {canonicalJson,canonicalReleaseJson,canonicalTargetProfileJson,ReleaseMaterialInputSchema,validatePermissionPlan}=await load('release.js');
const {ScenarioCatalogSchema,buildScenarioJob,scenarioJobCanonical,scenarioCatalogCanonical,verifyOfficialScenario,verifyScenarioJob}=await load('scenario-job.js');
const {buildScenarioCandidate,scenarioCandidateCanonical,scenarioCommunicationGrants,scenarioCommunicationGrantsCanonical,scenarioSrosTemplateCanonical,singleModuleScenarioLock}=await load('scenario-candidate.js');
const digest=value=>createHash('sha256').update(value).digest('hex');
const canonical=value=>Buffer.from(canonicalJson(value));
const catalog=ScenarioCatalogSchema.parse(JSON.parse(await readFile(resolve(args.get('--catalog')),'utf8')));
const identities=JSON.parse(await readFile(resolve(args.get('--identities')),'utf8'));
const signature=JSON.parse(await readFile(resolve(signed,'manifest.json'),'utf8'));
if(signature.purpose!=='disposable-test-only' || Date.parse(signature.notAfter)<=Date.now()) throw new Error('Test signature is absent or expired');
const suite=args.get('--suite')??'communication';
if(!['communication','lifecycle'].includes(suite)) throw new Error('Unknown fixture suite');
const lifecycle=suite==='lifecycle';
const names=lifecycle?['deployment-recovery','wasm-crash-isolation']:['permission-denial','message-surge','deployment','navigation-operation'];
const escape=value=>String(value).replaceAll('&','&amp;').replaceAll('"','&quot;').replaceAll('<','&lt;').replaceAll('>','&gt;');
const rule=(name,operations)=>({interface:name,availability:'callable',operations:operations.map(operation=>({operation,resources:[]}))});
const scenarioRows=[];
await mkdir(output,{recursive:false});
for(const name of names) {
  const owner=identities.scenarios?.[name];
  if(!owner || !identities.workspaceId || !identities.projectId || !identities.createdAt || !identities.region) throw new Error('Missing owner context: '+name);
  const scenario=catalog.scenarios.find(item=>item.id===name && item.revision===owner.scenarioRevision);
  if(!scenario?.rig) throw new Error('Catalog lacks the reviewed observer: '+name);
  const image=await readFile(resolve(signed,name,'bundle/main.wasm'));
  if(digest(image)!==signature.scenarios?.[name]?.signedSha256 || image.length!==signature.scenarios[name].bytes) throw new Error('Signed guest changed: '+name);
  const module=await WebAssembly.compile(image), imports=WebAssembly.Module.imports(module);
  const recovery=name==='deployment-recovery';
  const validImports=recovery ? imports.length===1 && imports[0].module==='wasi_snapshot_preview1' && imports[0].name==='clock_time_get' && imports[0].kind==='function' :
    lifecycle ? imports.length===0 : imports.every(row=>row.module==='uwvm_ros_v2'&&row.kind==='function');
  if(!WebAssembly.Module.customSections(module,'uwvm.wsea.v2').length || !validImports)
    throw new Error('Guest is not an embedded WSEA module for this suite: '+name);
  // topic.open validates its type capability through type.describe, even when
  // the guest does not directly import that interface.
  const operations=lifecycle?[]:[...new Set([...imports.map(row=>row.name),'type.describe'])].sort();
  const template=lifecycle?null:JSON.parse(scenarioSrosTemplateCanonical(name));
  const groups=new Map();
  const grant=(kind,alias,actions)=>groups.set(kind+'/'+alias,actions);
  if(!lifecycle) {
  grant('context','sros-context',['communication.profile.describe','context.open']);
  grant('node','sros-node',['communication.profile.describe','communication.open.take','node.open']);
  }
  for(const item of template?.topics??[]) {
    grant('type','sros-type-'+item.type.split('/').at(-1).toLowerCase(),['type.describe']);
    const actions=item.alias==='forbidden-challenge' ? ['communication.profile.describe'] :
      ['communication.profile.describe','communication.open.take','topic.open',...(item.role==='publisher'?['topic.publish']:['topic.reserve','topic.acknowledge'])];
    grant('topic',item.alias,actions);
  }
  const defaults={schema:'wros.permission-defaults.v1',revision:1,interfaces:[]};
  const declared={schema:'wros.module-permissions.v1',module:'main',interfaces:[...(lifecycle?[]:[rule('ros',operations),
    rule('local/clock.steady/steady',['clock.create','clock.read'])]),
      ...(recovery?[rule('wasip1',['clock_time_get']),rule('wasip1.clock',['monotonic-clock'])]:[]),
      ...[...groups].map(([key,actions])=>rule('communication/'+key,[...actions].sort()))]};
  const permissions={defaults,modules:[declared]}; validatePermissionPlan(permissions);
  const targetProfile={schema:'wros.target-profile.v1',compiler_hosts:[],targets:[{os:'linux',abi:'x86_64-gnu'}],wasm_modes:['wasm32']};
  const target=Buffer.from(canonicalTargetProfileJson(targetProfile));
  const entries=[{id:'defaults',type:'policy',bytes:canonical(defaults)}, {id:'permissions',type:'policy',bytes:canonical(declared)},
    {id:'target',type:'target-profile',bytes:target}, {id:'main',type:'wasm',bytes:image}];
  const policyDigest=digest(entries[0].bytes), resourceVersionId=owner.resourceVersionId;
  const objects=entries.map((entry,order)=>({id:entry.id,namespace:'qualification/test',version:'1',type:entry.type,order,
    digest:'sha256:'+digest(entry.bytes),size:entry.bytes.length,path:'objects/'+entry.id,locations:[],depends_on:[],license:'MIT',verification_refs:[],trust_policy:'sha256:'+policyDigest}));
  const lock={schema:'wros.lockfile.v1',release_id:resourceVersionId,created_at:identities.createdAt,objects,licenses:[]};
  const release={schema:'wros.release.v1',release_id:resourceVersionId,namespace:'qualification/test',version:'1',source_region:identities.region,
    storage_region:identities.region,execution_region:null,delivery_destination:null,security_generation:1,
    target_profile:'sha256:'+digest(target),lock_digest:'sha256:'+digest(canonicalReleaseJson(lock)),permission_plan:permissions,
    modules:[{id:'main',object:'sha256:'+digest(image),security_generation:1,format:'wasm32',memories:[],
      permissions_request:'sha256:'+digest(entries[1].bytes),signature_state:'signed',signature_refs:[]}],drivers:[],
    recommended_policy:'sha256:'+policyDigest,evidence_refs:[],redistribution_policy:'internal',
    maintenance:{supported_profiles:[],lifecycle:'development',known_limitations:[],vulnerability_impacts:[],update_refs:[],recovery_refs:[]}};
  const material=ReleaseMaterialInputSchema.parse({manifest:release,lock,targetProfile,sources:[
    {kind:'file',fileId:owner.fileIds?.defaults},{kind:'file',fileId:owner.fileIds?.permissions},
    {kind:'file',fileId:owner.fileIds?.target},{kind:'module',ordinal:0}]});
  const snapshot={resourceVersionId,revision:owner.revision,workspaceId:identities.workspaceId,projectId:identities.projectId,preload:[],
    main:{name:'main',sha256:digest(image),bytes:image.length,signedModuleId:'scenario.main',resourceVersionId,
      resourceVersionRevision:owner.revision,repositoryId:owner.repositoryId,commit:owner.commit,repositoryPath:owner.repositoryPath}};
  const selection={scenarioId:name,scenarioRevision:scenario.revision,seed:owner.seed,parameters:owner.parameters};
  const job=buildScenarioJob(selection,snapshot,material,digest,catalog,owner.resourceId);
  verifyScenarioJob(job,digest,catalog);verifyOfficialScenario(job,digest);
  const candidate=buildScenarioCandidate({runId:owner.runId,attemptId:owner.attemptId,leaseGeneration:owner.leaseGeneration,job,snapshot,material},digest);
  const grants=lifecycle?[]:scenarioCommunicationGrants(job), expected=[...groups].flatMap(([key,actions])=>actions.map(operation=>{
    const [type,alias]=key.split('/');return {type,alias,operation};
  })).sort((a,b)=>a.type.localeCompare(b.type)||a.alias.localeCompare(b.alias)||a.operation.localeCompare(b.operation));
  const key=row=>[row.type,row.alias,row.operation].join('/');
  if(grants.length!==expected.length || new Set(expected.map(key)).size!==expected.length || expected.some(row=>!grants.some(value=>key(value)===key(row))))
    throw new Error('Reviewed grants differ from the frozen permission plan');
  const xml=['<recommendations>',...operations.map(operation=>`  <interface name="${escape(operation)}" expose="allow"/>`),
    ...(recovery?['  <interface name="wasip1.clock_time_get" expose="allow"/>','  <wasip1-clock name="monotonic-clock" access="allow"/>']:[]),
    ...(lifecycle?['  <interface name="abi" expose="hidden"/>','  <interface name="permission.report" expose="hidden"/>']:
      ['  <interface name="permission.report" expose="hidden"/>']),
    ...(lifecycle?[]:['clock.create','clock.read'].map(operation=>`  <local-resource type="clock.steady" alias="steady" operation="${operation}" access="allow"/>`)),
    ...grants.map(row=>`  <communication-resource type="${escape(row.type)}" alias="${escape(row.alias)}" operation="${escape(row.operation)}" access="allow"/>`),
    ...(name==='permission-denial'?['  <communication-resource type="topic" alias="forbidden-challenge" operation="topic.open" access="deny"/>']:[]),
    '</recommendations>',''].join('\n');
  const engine=name==='wasm-crash-isolation'?'aot':'interpreter';
  // The native offline transaction locks the actual files seen by the deployer.
  // Its XML is distinct from the Hub's release lock.json.
  const moduleSha=digest(image);
  const {xml:nativeLock,pin}=singleModuleScenarioLock(job.production.modules[0],release.security_generation,digest,xml);
  const deployment=`<deployment id="scenario">${pin}<vm id="app" module-id="scenario.main" module="objects/${moduleSha}" sha256="${moduleSha}" policy="primary.policy" vm-policy="vm.policy" recommendations="recommendations.xml" engine="${engine}" uid="10001" gid="10001" memory-bytes="536870912" pids="16"/></deployment>\n`;
  const candidateText=scenarioCandidateCanonical(candidate), jobText=scenarioJobCanonical(job);
  const summary={purpose:'test-only-pending-owner-admission-and-review',scenario:name,revision:scenario.revision,
    jobSha256:digest(jobText),candidateSha256:digest(candidateText),catalogSha256:digest(scenarioCatalogCanonical(catalog)),
    ...(!lifecycle?{templateSha256:digest(scenarioSrosTemplateCanonical(name)),communicationGrantsSha256:digest(scenarioCommunicationGrantsCanonical(job))}:{}),
    deploymentSha256:digest(deployment),recommendationsSha256:digest(xml),nativeLockSha256:digest(nativeLock),
    signerSpkiSha256:signature.signerSpkiSha256,signatureNotAfter:signature.notAfter};
  const dir=resolve(output,name);await mkdir(resolve(dir,'objects'),{recursive:true});
  for(const entry of entries) await writeFile(resolve(dir,'objects',entry.id),entry.bytes);
  await writeFile(resolve(dir,'objects',digest(image)),image);
  const fetchInput=resolve(dir,'fetch-input');await mkdir(resolve(fetchInput,'objects','sha256'),{recursive:true});
  for(const entry of entries) await writeFile(resolve(fetchInput,'objects','sha256',digest(entry.bytes)),entry.bytes);
  await writeFile(resolve(fetchInput,'candidate.json'),candidateText);
  const files={'snapshot.json':canonical(snapshot),'material.json':canonical(material),'manifest.json':canonicalReleaseJson(release),
    'lock.json':canonicalReleaseJson(lock),'target-profile.json':target,'job.json':jobText,'candidate.json':candidateText,
    ...(!lifecycle?{'scenario-template.json':scenarioSrosTemplateCanonical(name),'communication-grants.json':scenarioCommunicationGrantsCanonical(job)}:{}),
    'recommendations.xml':xml,'deployment.xml':deployment,'scenario.lock':nativeLock,'bindings.json':canonical(summary)};
  for(const [file,content] of Object.entries(files))await writeFile(resolve(dir,file),content);
  scenarioRows.push(summary);
}
await writeFile(resolve(output,'index.json'),canonical({purpose:'test-only-pending-owner-admission-and-review',scenarios:scenarioRows}));
console.log(JSON.stringify({scenarios:scenarioRows}));
