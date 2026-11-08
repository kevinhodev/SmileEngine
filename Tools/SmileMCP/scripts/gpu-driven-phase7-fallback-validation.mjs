import {mkdir,writeFile} from "node:fs/promises";
import path from "node:path";
import {fileURLToPath} from "node:url";
import {Client} from "@modelcontextprotocol/sdk/client/index.js";
import {StdioClientTransport} from "@modelcontextprotocol/sdk/client/stdio.js";
const root=path.resolve(path.dirname(fileURLToPath(import.meta.url)),"../../..");
const out=path.join(root,"build/bin/Release/Captures/Validation/phase7-fallback");
const client=new Client({name:"smile-phase7-fallback",version:"1.0.0"});
const transport=new StdioClientTransport({command:process.execPath,args:[path.join(root,"Tools/SmileMCP/dist/index.js")],
  cwd:root,env:{...process.env,SMILE_ROOT:root},stderr:"pipe"});
function check(v,m){if(!v)throw new Error(m);}
async function call(name,args={}) {
  const r=await client.callTool({name,arguments:args},undefined,{timeout:660000,maxTotalTimeout:660000});
  const t=r.content.find(c=>c.type==="text")?.text??"{}";
  if(r.isError)throw new Error(`${name}: ${t}`);return JSON.parse(t);
}
async function close(){if((await call("smile_editor_status",{timeoutSeconds:1})).connected)
  await call("smile_close_editor",{timeoutSeconds:120});}
const report={startedAt:new Date().toISOString(),scenes:[]};
try {
  await client.connect(transport);
  check(!(await call("smile_editor_status",{timeoutSeconds:1})).connected,"An editor is already connected; keep the existing session");
  for(const size of process.argv.includes("--1m")?["10k","1M"]:["10k"]) {
    const scene={key:size,profiles:[]};report.scenes.push(scene);
    await call("smile_run_editor",{configuration:"Release",scenePath:`build/Tests/SyntheticScenes/Synthetic_${size}.sscene`,
      waitUntilReady:true,startupTimeoutSeconds:300});
    scene.editorStatus=await call("smile_editor_status",{timeoutSeconds:3});
    check(scene.editorStatus.protocolVersion===21,"diagnostic smoke requires editor protocol 21");
    for(const enabled of [false,true,false]) {
      await call("smile_profile_configure",{preset:"controlled_native",bookmarkSlot:1,timeOfDayHours:16,
        backgroundThrottle:false,bindlessMaterials:true,bindlessTransforms:true,gpuIndirectMainView:enabled,
        gpuCulling:enabled,gpuIndirectSun:enabled,gpuIndirectLocal:false,sunShadows:true,shadowCascadeCache:false,restirDI:false});
      await call("smile_gi_configure",{ddgiEnabled:false,indirectPrimary:"off"});
      const p=await call("smile_profile_gpu",{warmupSeconds:1,samples:5,intervalMs:200,includeSamples:true});
      scene.profiles.push({enabled,profile:p});
      check(p.cpu.rasterFallback?.scope==="preCullPartition","summary lost rasterFallback");
      if(enabled)check(p.cpu.rasterFallback.scratchBytesReserved>=p.cpu.materialTable.rows*8,"reserved CPU scratch missing");
      for(const sample of p.samples) {
        const d=sample.cpu.rasterFallback;
        for(const key of ["main","shadows"]) {
          const g=d[key];check(g.enabled===enabled,`${size}/${key}: effective partition differs`);
          check(g.considered===(enabled?sample.cpu.scene.drawItems:0),`${size}/${key}: denominator is not the production pre-cull list`);
          check(Object.values(g.reasons).reduce((a,b)=>a+b,0)===g.considered,"partition did not close");
          // Synthetic fixture has three supported raster classes and no Blend or invalid meshes.
          check(g.reasons.eligible===g.considered&&g.topMaterials.length===0,"valid fixture gained CPU offenders");
        }
      }
      check(JSON.stringify(p.cpu.rasterFallback)===JSON.stringify(p.samples.at(-1).cpu.rasterFallback),"summary is not the latest CPU diagnostic");
    }
    const logs=await call("smile_get_latest_logs",{sessions:1,tailLines:1000});
    scene.log=logs.sessions?.[0];check(scene.log?.lines?.length>0,"editor log missing");
    check(!scene.log.lines.some(s=>/D3D12.*ERROR|DXGI_ERROR|DEVICE_REMOVED|\[ERR\s*\]/i.test(s)),"editor logged an error");
    await close();console.log(`[phase7-fallback] ${size}: OFF/ON/OFF, snapshot and summary passed`);
  }
  report.passed=true;
} catch(e) {report.passed=false;report.error=e.stack??String(e);console.error(report.error);process.exitCode=1;
} finally {
  // Do not close a session that existed before the script acquired an editor.
  if(report.scenes.length)try{await close();}catch{}
  report.finishedAt=new Date().toISOString();await mkdir(out,{recursive:true});
  const dest=path.join(out,`phase7-fallback-${report.finishedAt.replaceAll(":","-").replaceAll(".","-")}.json`);
  await writeFile(dest,JSON.stringify(report,null,2),"utf8");console.log(dest);await client.close();
}
