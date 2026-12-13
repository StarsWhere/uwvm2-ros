// Allocate disposable test identities; owner admission is supplied by the execution test harness.
import { randomUUID } from 'node:crypto';
import { execFileSync } from 'node:child_process';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { resolve } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const args=new Map();
for(let i=2;i<process.argv.length;i+=2) {
  if(!process.argv[i]?.startsWith('--') || !process.argv[i+1] || args.has(process.argv[i])) throw new Error('Expected distinct --name value pairs');
  args.set(process.argv[i],process.argv[i+1]);
}
for(const name of ['--hub','--catalog','--signed','--output']) if(!args.has(name)) throw new Error('Missing '+name);
if([...args.keys()].some(name=>!['--hub','--catalog','--signed','--output','--suite','--navigation-max-duration-ms'].includes(name))) throw new Error('Unexpected argument');
const hub=resolve(args.get('--hub')), output=resolve(args.get('--output'));
const {ScenarioCatalogSchema}=await import(pathToFileURL(resolve(hub,'packages/contracts/dist/domains/scenario-job.js')).href);
const raw=await readFile(resolve(args.get('--catalog'))),catalog=ScenarioCatalogSchema.parse(JSON.parse(raw.toString('utf8')));
const suite=args.get('--suite')??'communication';
if(!['communication','lifecycle'].includes(suite)) throw new Error('Unknown fixture suite');
const duration=args.get('--navigation-max-duration-ms');
if(duration!==undefined && (suite!=='communication' || !/^[1-9][0-9]*$/.test(duration) || !Number.isSafeInteger(Number(duration))))
  throw new Error('Expected a positive navigation duration in milliseconds for the communication suite');
const names=suite==='lifecycle'?['deployment-recovery','wasm-crash-isolation']:['permission-denial','message-surge','deployment','navigation-operation'];
const parameters={'permission-denial':[],'message-surge':[{name:'burstCount',value:3},{name:'maxDurationMs',value:30000}],
  deployment:[{name:'maxDurationMs',value:30000}],'navigation-operation':[{name:'maxDurationMs',value:Number(duration??30000)}],
  'deployment-recovery':[{name:'maxDurationMs',value:300000}],'wasm-crash-isolation':[]};
const identities={purpose:'isolated-test-owners',workspaceId:randomUUID(),projectId:randomUUID(),createdAt:new Date().toISOString(),region:'CN',scenarios:{}};
for(const name of names) {
  const selected=catalog.scenarios.filter(item=>item.id===name);
  if(selected.length!==1 || !selected[0].rig) throw new Error('Expected exactly one reviewed scenario with observer: '+name);
  identities.scenarios[name]={resourceId:randomUUID(),resourceVersionId:randomUUID(),revision:1,repositoryId:randomUUID(),
    repositoryPath:'fixtures/'+name+'/main.wasm',commit:'a'.repeat(64),runId:randomUUID(),attemptId:randomUUID(),leaseGeneration:1,
    fileIds:{defaults:randomUUID(),permissions:randomUUID(),target:randomUUID()},scenarioRevision:selected[0].revision,seed:42,parameters:parameters[name]};
}
await mkdir(output,{recursive:false});
await writeFile(resolve(output,'catalog.json'),raw);await writeFile(resolve(output,'owners.json'),JSON.stringify(identities));
const assemble=fileURLToPath(new URL('./assemble.mjs',import.meta.url));
execFileSync(process.execPath,[assemble,'--hub',hub,'--catalog',resolve(output,'catalog.json'),'--identities',resolve(output,'owners.json'),
  '--signed',resolve(args.get('--signed')),'--output',resolve(output,'result'),'--suite',suite],{stdio:'inherit'});
console.log('Isolated test fixture:',output);
