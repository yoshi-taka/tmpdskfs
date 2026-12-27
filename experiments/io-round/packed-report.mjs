import fs from 'node:fs';
import assert from 'node:assert/strict';
const path=process.argv[2];
const med=a=>{
  assert(a.length&&a.every(Number.isFinite));
  const s=a.toSorted((x,y)=>x-y);
  return (s[Math.floor(s.length/2)]+s[Math.floor((s.length-1)/2)])/2;
};
const fmt=x=>+x.toFixed(3);
const round2=process.argv[3]==='bulk';
const modes=['base','pack',...(round2?['bulk','dense','shared']:['single','tiny','arena']),'combined','both','bundled','rc','ext4','tmpfs'];
const cases=['501','half','churn','edit','read','4096','tar','ci'];
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const dirs=fs.readdirSync(path).filter(d=>d.match(/^(.*)-\d+$/)?.[1]===arch).sort();
  assert(dirs.length>=2);
  const read=(d,f)=>fs.readFileSync(`${path}/${d}/${f}`,'utf8').trim().split('\n');
  const byJob=dirs.map(d=>{
    const rows=read(d,'data.jsonl').map(JSON.parse);
    assert.equal(rows.length,496);
    const map=new Map(rows.map(r=>[[r.test,r.mode,r.rep,+r.trace].join(),r]));
    assert.equal(map.size,rows.length);
    for(const r of rows){
      if(modes.indexOf(r.mode)<7&&['501','half','churn','edit','read','4096'].includes(r.test)){
        const expected=({half:2523136,churn:0,4096:40960000})[r.test]??5042176;
        assert.equal(r.alloc,expected,JSON.stringify(r));
      }
    }
    return (test,mode,i,t=0)=>{
      const row=map.get([test,mode,i,t].join());
      assert(row,`${d} ${test} ${mode} ${i} ${t}`);
      return row;
    };
  });
  console.log(arch,dirs.length,'jobs');
  for(const test of cases){
    const rows=m=>byJob.flatMap(get=>[1,2,3,4,5].map(i=>get(test,m,i)));
    for(const mode of modes){
      const b=rows(mode);
      const metrics=['total','create','pack','syncfs','backing','alloc'].filter(k=>k in b[0])
        .map(k=>`${k}=${fmt(med(b.map(r=>r[k])))}`);
      const trace=modes.indexOf(mode)<7?byJob.map(get=>get(test,mode,5,1)):[];
      const counters=['calls','members','groups','submitted'].filter(k=>trace[0]?.[k]!=null)
        .map(k=>`${k}=${trace.map(r=>r[k]).join('/')}`);
      console.log(test,mode,...metrics,...counters);
      const refs=round2?{bulk:['pack'],dense:['combined','bundled'],shared:['both','dense','bundled']}:{pack:['single'],both:['arena','combined','bundled'],arena:['tiny'],combined:['tiny','bundled']};
      for(const ref of new Set(['base',...refs[mode]??[]])){
        if(ref===mode)continue;
        const a=rows(ref);
        const pct=b.map((r,i)=>100*(r.total/a[i].total-1));
        const jobs=byJob.map((_,i)=>fmt(med(pct.slice(5*i,5*i+5))));
        console.log('delta',test,mode,ref,fmt(med(pct)),pct.filter(x=>x<0).length,jobs.join('/'));
      }
    }
  }
}
