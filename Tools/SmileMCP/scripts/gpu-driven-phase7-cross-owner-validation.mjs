import {copyFile,mkdir,readFile,writeFile} from "node:fs/promises";
import path from "node:path";
import {fileURLToPath} from "node:url";
import {Client} from "@modelcontextprotocol/sdk/client/index.js";
import {StdioClientTransport} from "@modelcontextprotocol/sdk/client/stdio.js";
const root=path.resolve(path.dirname(fileURLToPath(import.meta.url)),"../../..");
const benchmark=process.argv.includes("--benchmark");
const csmBreakdown=process.argv.includes("--csm-breakdown");
if(csmBreakdown&&!benchmark)throw new Error("--csm-breakdown requires --benchmark");
const out=path.join(root,`build/bin/Release/Captures/Validation/phase7-cross-owner${benchmark?"-ab":""}`);
const client=new Client({name:"smile-phase7-cross-owner",version:"1.0.0"});
const transport=new StdioClientTransport({command:process.execPath,args:[path.join(root,"Tools/SmileMCP/dist/index.js")],
  cwd:root,env:{...process.env,SMILE_ROOT:root},stderr:"pipe"});
function check(v,m){if(!v)throw new Error(m);}
async function call(name,args={}){
  const r=await client.callTool({name,arguments:args},undefined,{timeout:660000,maxTotalTimeout:660000});
  const t=r.content.find(c=>c.type==="text")?.text??"{}";
  if(r.isError)throw new Error(`${name}: ${t}`);return JSON.parse(t);
}
async function close(){if((await call("smile_editor_status",{timeoutSeconds:1})).connected)
  await call("smile_close_editor",{timeoutSeconds:120});}
async function fixture(key){
  const src=path.join(root,`build/Tests/SyntheticScenes/Synthetic_${key}`);
  const dst=path.join(root,`build/Tests/CrossOwnerValidation/Shared_${key}`);
  await mkdir(path.dirname(dst),{recursive:true});
  for(const ext of [".sscene",".smesh",".cameras.json"])await copyFile(src+ext,dst+ext);
  const c=JSON.parse(await readFile(dst+".cameras.json","utf8")).slots.find(s=>s.index===1);
  check(c,"internal bookmark missing");
  const common={color:[1,0.9,0.8],intensity:500,radius:30,enabled:true,castShadows:true,rtWeight:0};
  await writeFile(dst+".lights.json",JSON.stringify({version:1,lights:[
    {...common,name:"Shared-source spot",type:"spot",position:[c.posX-4,c.posY+8,c.posZ+5],direction:[0,-0.8,0.6],innerConeDeg:30,outerConeDeg:60},
    {...common,name:"Shared-source point",type:"point",position:[c.posX+4,c.posY+5,c.posZ+8]}]},null,2),"utf8");
  return path.relative(root,dst+".sscene");
}
const report={schema:2,mode:benchmark?"same-executable-sharing-ab":"source-availability",csmBreakdown,startedAt:new Date().toISOString(),scenes:[]};
try{
  await client.connect(transport);
  check(!(await call("smile_editor_status",{timeoutSeconds:1})).connected,"An editor is already connected; keep the existing session");
  for(const key of process.argv.includes("--1m")?["10k","1M"]:["10k"]){
    const scene={key,arms:[],captures:[]};report.scenes.push(scene);
    await call("smile_run_editor",{configuration:"Release",scenePath:await fixture(key),waitUntilReady:true,startupTimeoutSeconds:300});
    scene.editorStatus=await call("smile_editor_status",{timeoutSeconds:3});
    check(scene.editorStatus.protocolVersion===21,"cross-owner validation requires protocol 21");
    const arms=benchmark?[["off_a",true,false,false],["on",true,false,true],["off_b",true,false,false],["on_b",true,false,true]]:
      [["independent_a",false,false,true],["shared",true,false,true],["independent_b",false,false,true],["cached",true,true,true]];
    const count=benchmark?24:8;
    for(const [label,sun,cache,sharing] of arms){
      const cfg=await call("smile_profile_configure",{preset:"controlled_native",bookmarkSlot:1,timeOfDayHours:16,
        backgroundThrottle:false,bindlessMaterials:true,bindlessTransforms:true,gpuIndirectMainView:true,gpuCulling:true,
        gpuIndirectLocal:true,gpuIndirectSun:sun,gpuShadowSourceSharing:sharing,sunShadows:true,shadowCascadeCache:cache,restirDI:false});
      check(cfg.settings.gpuIndirectSun===sun&&cfg.settings.shadowCascadeCache===cache&&cfg.settings.sunShadows,"effective CSM settings differ");
      check(cfg.settings.gpuShadowSourceSharing===sharing,"source-sharing policy readback differs");
      await call("smile_gi_configure",{ddgiEnabled:false,indirectPrimary:"off"});
      const p=await call("smile_profile_gpu",{warmupSeconds:benchmark?6:4,samples:count,intervalMs:benchmark?250:200,includeSamples:true});
      scene.arms.push({label,profile:p});
      check(p.samples.length===count&&new Set(p.samples.map(s=>s.cpu.sourceFrameIndex)).size===count,"missing or repeated CPU frames");
      if(benchmark)check(p.directGpu.distinctFrames===count,"repeated direct GPU frames");
      const shared=sharing&&sun&&!cache;
      for(const s of p.samples){
        check(s.settings.gpuShadowSourceSharing===sharing&&s.settings.gpuIndirectSun===sun&&
          s.settings.gpuIndirectLocal===true&&s.settings.shadowCascadeCache===cache,"sample provenance differs from requested arm");
        const x=s.cpu.localIndirect;
        check(x.active&&x.viewsRecorded===7&&x.validViews>=7&&x.lastReason===0&&x.gpuReason===0&&x.fullListBuilds===0,"local streams invalid");
        check(x.spotJobs===1&&x.cubeJobs===1,"fixture must schedule both local light types");
        if(shared)check(s.cpu.sunIndirect.active&&s.cpu.sunIndirect.gpuReason===0&&s.cpu.passes.find(q=>q.key==="sunShadows").indirectCalls>0,"CSM must actually produce a current source");
        if(cache)check(s.cpu.sunIndirect.staticRefreshMask===0,"static fixture did not settle in the CSM cache");
        if(benchmark){
          check(s.cpu.sunIndirect.active&&s.cpu.sunIndirect.gpuReason===0&&s.cpu.sunIndirect.staticRefreshMask===15,"CSM did not redraw all cascades");
          for(const name of ["Frame (GPU)","Sombras — sol (CSM)","Sombras — locais"]){
            const t=s.direct.find(t=>t.name===name);
            check(t&&Number.isFinite(t.rawMilliseconds)&&t.rawMilliseconds>0,`${label}: raw GPU timing missing for ${name}`);
          }
          if(csmBreakdown){
            const parts=s.direct.filter(t=>/^CSM (stream|raster) /.test(t.name));
            check(parts.length===8,"static fixture requires four CSM stream and four raster scopes");
            let total=0;
            for(let c=0;c<4;c++)for(const stage of ["stream","raster"]){
              const rows=parts.filter(t=>t.name===`CSM ${stage} S${c}`);
              check(rows.length===1&&Number.isFinite(rows[0].rawMilliseconds)&&rows[0].rawMilliseconds>=0,"CSM part timing missing/invalid");
              total+=rows[0].rawMilliseconds;
            }
            check(total<=s.direct.find(t=>t.name==="Sombras — sol (CSM)").rawMilliseconds+0.001,"disjoint CSM parts exceed their parent");
          }
        }
      }
      for(let i=1;i<p.samples.length;i++){
        const a=p.samples[i-1].cpu,b=p.samples[i].cpu,n=b.sourceFrameIndex-a.sourceFrameIndex;
        check(b.localIndirect.sourceImports-a.localIndirect.sourceImports===(shared?n:0),`${label}: source imports do not match the frame tickets`);
        check(b.localIndirect.sourceExpansions-a.localIndirect.sourceExpansions===(shared?0:n),`${label}: independent expansion did not match source availability`);
      }
      check(JSON.stringify(p.cpu.localIndirect)===JSON.stringify(p.samples.at(-1).cpu.localIndirect),"summary is not the latest cumulative source counters");
      if(benchmark){
        const c=await call("smile_capture_frame",{bookmarkSlot:1,warmupFrames:64,preset:"scientific",resetHistory:true,
          pinTimeOfDay:true,timeOfDayHours:16,timeoutSeconds:600,includeImage:false});
        const m=c.manifest;
        check(m.gpuShadowSourceSharing===sharing&&m.gpuIndirectSun&&m.gpuIndirectLocal&&m.useSunShadows&&!m.shadowCascadeCache,
          "capture did not keep both indirect shadow consumers active");
        check(!m.useGI&&!m.restirDI&&m.historyReset&&m.temporalSampleIndex===64,"capture isolation or temporal phase differs");
        scene.captures.push({label,pngPath:c.pngPath,manifestPath:c.manifestPath});
      }
    }
    const logs=await call("smile_get_latest_logs",{sessions:1,tailLines:1000});scene.log=logs.sessions?.[0];
    check(scene.log?.lines?.length>0,"editor log missing");
    check(!scene.log.lines.some(s=>/D3D12.*ERROR|DXGI_ERROR|DEVICE_REMOVED|\[ERR\s*\]/i.test(s)),"editor logged an error");
    await close();console.log(`[phase7-cross-owner] ${key}: ${benchmark?"same-executable OFF/ON/OFF/ON profiles; pixels pending":"independent/shared/independent/cached source counters passed"}`);
  }
  report.passed=true;
}catch(e){report.passed=false;report.error=e.stack??String(e);console.error(report.error);process.exitCode=1;
}finally{
  if(report.scenes.length)try{await close();}catch{}
  report.finishedAt=new Date().toISOString();await mkdir(out,{recursive:true});
  const dest=path.join(out,`phase7-cross-owner-${report.finishedAt.replaceAll(":","-").replaceAll(".","-")}.json`);
  await writeFile(dest,JSON.stringify(report,null,2),"utf8");console.log(dest);await client.close();
}
