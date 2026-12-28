import fs from 'node:fs';
import assert from 'node:assert/strict';
const root=process.argv[2];
const median=xs=>{
  assert(xs.length&&xs.every(Number.isFinite));
  const s=xs.toSorted((a,b)=>a-b);
  return (s[(s.length-1)>>1]+s[s.length>>1])/2;
};
const fmt=x=>+x.toFixed(3);
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const dirs=fs.readdirSync(root).filter(d=>d.match(/^(.*)-\d+$/)?.[1]===arch).sort();
  assert.equal(dirs.length,4);
  console.log(arch);
  const jobs=dirs.map(d=>{
    const rows=fs.readFileSync(`${root}/${d}/data.jsonl`,'utf8').trim().split('\n').map(JSON.parse);
    const map=new Map(rows.map(r=>[[r.test,r.mode,r.rep,+r.trace].join(),r]));
    assert.equal(map.size,rows.length);
    for(const r of rows){
      if(r.failed!=null)assert.equal(r.failed,0);
      r.upper??=0;
      r.lower=r.sync-r.upper;
    }
    return map;
  });
  const all=Array.from(jobs[0].values());
  const tests=new Set(all.map(r=>r.test)),modes=new Set(all.map(r=>r.mode));
  const reps=Math.max(...all.map(r=>r.rep));
  if(modes.has('pipe')){
    assert.equal(modes.size,9);
    assert.equal(tests.size,10);
    assert.equal(reps,5);
    for(const job of jobs)assert.equal(job.size,500);
  }
  for(const test of tests){
    const rows=m=>jobs.flatMap(j=>Array.from({length:reps},(_,i)=>j.get([test,m,i+1,0].join())));
    for(const mode of modes){
      const b=rows(mode),t=jobs.map(j=>j.get([test,mode,reps,1].join()));
      const metrics=['total','work','upper','lower','clear','alloc'].filter(k=>k in b[0]);
      console.log(test,mode,...metrics.map(k=>`${k}=${fmt(median(b.map(r=>r[k])))}`),
        ...['calls','kicks','failed'].filter(k=>t[0]?.[k]!=null).map(k=>`${k}=${t.map(r=>r[k]).join('/')}`));
      for(const ref of ['base','bundled',...(modes.has('plain')&&['pipe','combo'].includes(mode)?['plain']:[])]){
        if(mode===ref)continue;
        const a=rows(ref);
        const pct=b.map((r,i)=>100*(r.total/a[i].total-1));
        console.log('delta',test,mode,ref,fmt(median(pct)),pct.filter(x=>x<0).length,
          jobs.map((_,i)=>fmt(median(pct.slice(i*reps,(i+1)*reps)))).join('/'),
          ...metrics.map(k=>`${k}=${fmt(median(b.map((r,i)=>r[k]-a[i][k])))}`));
      }
    }
  }
}
