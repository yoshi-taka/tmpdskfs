import fs from 'node:fs';
import assert from 'node:assert/strict';
const med=a=>{a.sort((x,y)=>x-y);return (a[Math.floor((a.length-1)/2)]+a[Math.floor(a.length/2)])/2};
const fmt=a=>+med(a).toFixed(3);
const root=process.argv[2];
const groups={};
const locks=new Set();
assert.equal(fs.readdirSync(root).length,4);
for(const d of fs.readdirSync(root)){
 const path=root+'/'+d+'/';
 const host=fs.readFileSync(path+'host','utf8');
 const arch=host.includes('aarch64')?'arm64':'x86';
 const lock=host.match(/([a-f0-9]{64})  package-lock.json/);
 if(lock)locks.add(lock[1]);
 const rows=fs.readFileSync(path+'five.jsonl','utf8').trim().split('\n').map(x=>JSON.parse(x));
 const keys=new Set(rows.map(r=>[r.test,r.mode,r.rep].join(':')));
 assert.equal(keys.size,rows.length);
 for(const r of rows)assert(r.rep>=1&&r.rep<=5);
 const pairs=groups[arch]??={};
 for(const row of rows){
   const id=row.test+' '+row.mode;
   const ref=rows.filter(x=>x.test===row.test&&x.rep===row.rep&&x.mode===(process.env.REF||'base'));
   assert.equal(ref.length,1);
   (pairs[id]??=[]).push([ref[0],row]);
 }
}
assert(locks.size<=1);
for(const [arch,pairs] of Object.entries(groups)){
 for(const [id,rows] of Object.entries(pairs).sort()){
   assert.equal(rows.length,10);
   const out=[];
   for(const k of Object.keys(rows[0][1])){
     if(['rep','test','mode'].includes(k))continue;
     const v=rows.map(([b,r])=>r[k]);
     if(!rows.every(([b])=>b[k]>0)||k.endsWith('bytes')||['alloc','written'].includes(k)){out.push(`${k}:${fmt(v)}`);continue}
     const delta=rows.map(([b,r])=>100*(r[k]/b[k]-1));
     out.push(`${k}:${fmt(v)}(${fmt(delta)}%,${delta.filter(d=>d<0).length})`);
   }
   console.log(arch,id,out.join(' '));
 }
}
