import fs from 'node:fs';
import assert from 'node:assert/strict';
const root=process.argv[2];
const med=a=>{const b=a.toSorted((x,y)=>x-y);return (b[Math.floor((b.length-1)/2)]+b[Math.floor(b.length/2)])/2};
const f=x=>Number(x.toFixed(2));
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const hosts=[1,2,3,4].map(n=>{
    const path=`${root}/${arch}-${n}`;
    const host=fs.readFileSync(`${path}/host`,'utf8');
    assert(host.includes(arch.endsWith('arm')?'aarch64':'x86_64'));
    const data=fs.readFileSync(`${path}/data.jsonl`,'utf8').trim().split('\n').map(JSON.parse);
    const rows=new Map(data.map(r=>[[r.test,r.mode,r.rep,+r.trace].join(),r]));
    assert.equal(rows.size,data.length);
    return (test,mode,i,trace=0)=>{
      const r=rows.get([test,mode,i,trace].join());
      assert(r,`${path}: ${test},${mode},${i},${trace}`);
      return r;
    };
  });
  console.log(arch);
  for(const test of ['0','1','501','4096','16384','half','churn','tar','ci']){
    const first=process.argv[3]==='first';
    const modes=['base','bundled',...first?['control','eager']:['rc','candidate'],'ext4','tmpfs',...first&&test==='tar'?['build']:[]];
    const rows=mode=>hosts.flatMap(get=>[1,2,3,4,5].map(i=>get(test,mode,i)));
    const values=(mode,k)=>rows(mode).map(r=>r[k]);
    const keys=['create','unlink','syncfs','backing','total','alloc'].filter(k=>rows('base')[0][k]!==undefined);
    for(const mode of modes){
      const ref=mode==='eager'?'control':mode==='base'?'bundled':'base';
      const delta=values(mode,'total').map((v,i)=>100*(v/values(ref,'total')[i]-1));
      const runner=hosts.map((_,i)=>med(delta.slice(5*i,5*i+5)));
      const medians=keys.filter(k=>rows(mode)[0][k]!==undefined).map(k=>{
        assert(values(mode,k).every(v=>Number.isFinite(v)&&v>=0));
        return `${k}=${f(med(values(mode,k)))}`;
      }).join(' ');
      console.log(`${test} ${mode} ${medians} vs ${ref}: ${f(med(delta))}% wins=${delta.filter(v=>v<0).length} runner=${runner.map(f)}`);
    }
    if(!first&&['0','501','churn','tar','ci'].includes(test)){
      for(const mode of ['base','candidate']){
        const traces=hosts.map(get=>get(test,mode,5,1));
        console.log(test,mode,'allocRequests',traces.map(r=>Number((r.beforeRead??r.stats).match(/temp_alloc_bytes=(\d+)/)[1])).join());
      }
    }
    if(first&&['501','churn','tar'].includes(test)){
      for(const mode of ['control','eager',...test==='tar'?['build']:[]]){
        const traces=hosts.map(get=>get(test,mode,5,1));
        console.log(test,mode,'ms',traces[0].spans.map((_,i)=>f(med(traces.map(r=>r.spans[i]))/1e6)).join(),traces[0].beforeRead??traces[0].stats,traces[0].folios);
      }
    }
  }
}
