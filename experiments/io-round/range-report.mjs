import fs from 'node:fs';
import assert from 'node:assert/strict';
const root=process.argv[2];
const modes=['base','control','solo','pack','batch','locked','old','bundled','rc','ext4','tmpfs'];
const refs={base:['old'],control:['base'],solo:['control'],pack:['solo','base'],batch:['pack','base','locked','bundled'],locked:['base']};
const median=xs=>{
  assert(xs.length&&xs.every(Number.isFinite));
  const a=xs.toSorted((x,y)=>x-y);
  return (a[(a.length-1)>>1]+a[a.length>>1])/2;
};
const f=x=>+x.toFixed(4);
const lines=(dir,file)=>fs.readFileSync(`${root}/${dir}/${file}`,'utf8').trim().split('\n');
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const dirs=fs.readdirSync(root).filter(d=>d.match(/^(.*)-\d+$/)?.[1]===arch).sort();
  assert.equal(dirs.length,4);
  console.log(arch);
  const jobs=dirs.map(d=>{
    const rows=lines(d,'data.jsonl').map(JSON.parse);
    const map=new Map(rows.map(r=>[[r.test,r.mode,r.rep,+r.trace].join(),r]));
    assert.equal(rows.length,488);
    assert.equal(map.size,rows.length);
    for(const r of rows){
      if(modes.indexOf(r.mode)<6&&!['tar','ci'].includes(r.test)){
        const expected=({half:2523136,churn:0,4096:40960000})[r.test]??5042176;
        if(r.alloc!==expected)console.log('allocation-delta',d,r.test,r.mode,r.rep,r.trace,r.alloc-expected);
        if(r.test==='churn')assert.equal(r.alloc,0);
      }
    }
    return (test,m,i,t=0)=>{
      const r=map.get([test,m,i,t].join());
      assert(r,`${d} ${test} ${m} ${i}`);
      return r;
    };
  });
  for(const test of ['501','half','churn','edit','read','4096','tar','ci']){
    const rows=m=>jobs.flatMap(get=>[1,2,3,4,5].map(i=>get(test,m,i)));
    for(const mode of modes){
      const b=rows(mode),t=modes.indexOf(mode)<6?jobs.map(get=>get(test,mode,5,1)):[];
      const metrics=['total','create','unlink','syncfs','backing','alloc'].filter(k=>k in b[0])
        .map(k=>`${k}=${f(median(b.map(r=>r[k])))}`);
      const counters=['calls','members','groups','passes','visits','canceled'].filter(k=>t[0]?.[k]!=null)
        .map(k=>`${k}=${t.map(r=>r[k]).join('/')}`);
      console.log(test,mode,...metrics,...counters);
      for(const ref of refs[mode]??[]){
        const a=rows(ref);
        const pct=b.map((r,i)=>100*(r.total/a[i].total-1));
        const delta=['total','create','syncfs','backing'].filter(k=>k in b[0])
          .map(k=>`${k}=${f(median(b.map((r,i)=>r[k]-a[i][k])))}`);
        const byJob=jobs.map((_,i)=>f(median(pct.slice(i*5,i*5+5))));
        console.log('delta',test,mode,ref,f(median(pct)),pct.filter(x=>x<0).length,byJob.join('/'),...delta);
      }
    }
  }
}
