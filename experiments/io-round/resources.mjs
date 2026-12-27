import fs from 'node:fs';
import assert from 'node:assert/strict';
const root=process.argv[2];
const med=a=>{const b=a.toSorted((x,y)=>x-y);return (b[Math.floor((b.length-1)/2)]+b[Math.floor(b.length/2)])/2};
const f=x=>Number(x.toFixed(3));
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const dirs=[1,2].map(i=>`${arch}-${i}`);
  const read=p=>fs.readFileSync(`${root}/${p}`,'utf8').trim().split('\n');
  if(dirs.every(d=>fs.existsSync(`${root}/confirm/${d}/base-1.csv`))){
    const pmu=mode=>dirs.flatMap(d=>Array.from({length:5},(_,i)=>{
      const rows=read(`confirm/${d}/${mode}-${i+1}.csv`).filter(l=>l&&!l.startsWith('#')).map(l=>l.split(','));
      assert(rows.every(r=>Number(r[4])>=99&&Number(r[0])>0));
      return Object.fromEntries(rows.map(r=>[r[2],+r[0]/10000]));
    }));
    const a=pmu('base'),b=pmu('candidate');
    for(const k of Object.keys(a[0])){
      const delta=b.map((x,i)=>100*(x[k]/a[i][k]-1));
      console.log(arch,k,f(med(a.map(r=>r[k]))),f(med(b.map(r=>r[k]))),f(med(delta)),delta.filter(x=>x<0).length);
    }
  }
  for(const [folder,file,reps] of [['confirm','memory',5],['repeat','memory',10],['repeat','limited',5]]){
    if(!fs.existsSync(`${root}/${folder}`))continue;
    const samples=dirs.flatMap(d=>{
      const rows=read(`${folder}/${d}/${file}`).map(r=>r.split(' '));
      assert(rows.every(r=>r.length===6&&+r[2]>0&&+r[5]>0));
      return Array.from({length:reps},(_,i)=>mode=>{
        const found=rows.filter(r=>r[0]===mode&&+r[1]===i+1);
        assert.equal(found.length,1);
        return found[0];
      });
    });
    for(const mode of reps===10?['sham','candidate']:['candidate']){
      const delta=samples.map(get=>(get(mode)[2]-get('base')[2])/1024);
      console.log(arch,folder,file,mode,'peak KiB Δ median/min/max/median(abs)',med(delta),Math.min(...delta),Math.max(...delta),med(delta.map(Math.abs)),'slab Δ',med(samples.map(get=>get(mode)[4]-get('base')[4])));
    }
  }
}
