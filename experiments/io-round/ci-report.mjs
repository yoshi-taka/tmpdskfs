import fs from 'node:fs';
import assert from 'node:assert/strict';
const root=process.argv[2];
const modes=['base','control','small','medium','large','bundled','rc','ext4','tmpfs'];
const tests=['git','edits','tar','discard','npm','pnpm','cargo'];
const hold=process.argv[3]==='hold';
if(hold){
  modes.splice(1,4,'medium','hold');
  tests.push('parallel');
}
const median=a=>{
  assert(a.length&&a.every(Number.isFinite));
  const s=a.toSorted((x,y)=>x-y);
  return (s[(s.length-1)>>1]+s[s.length>>1])/2;
};
const f=x=>+x.toFixed(3);
const lines=(d,k)=>fs.readFileSync(`${root}/${d}/${k}`,'utf8').trim().split('\n');
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const dirs=fs.readdirSync(root).filter(d=>d.match(/^(.*)-\d+$/)?.[1]===arch).sort();
  assert.equal(dirs.length,hold?4:2);
  console.log(arch);
  const jobs=dirs.map(d=>{
    const rows=lines(d,'data.jsonl').map(JSON.parse);
    const map=new Map(rows.map(r=>[[r.test,r.mode,r.rep,+r.trace].join(),r]));
    assert.equal(rows.length,hold?304:343);
    assert.equal(map.size,rows.length);
    for(const r of rows){
      if(r.accepted!==undefined){
        assert(r.accepted<=({small:4096,medium:16384,hold:16384,large:65536})[r.mode]*(r.test==='edits'?2:1));
        assert.equal(r.retries,0);
      }
    }
    return (test,m,i,t=0)=>{
      const r=map.get([test,m,i,t].join());
      assert(r,`${d} ${test} ${m} ${i}`);
      return r;
    };
  });
  for(const test of tests){
    const rows=m=>jobs.flatMap(get=>[1,2,3,4,5].map(i=>get(test,m,i)));
    for(const mode of modes){
      const b=rows(mode),t=['base','small','medium','large','hold'].includes(mode)?jobs.map(get=>get(test,mode,5,1)):[];
      const metrics=['total','mount','work','sync','clear','alloc'].filter(k=>k in b[0])
        .map(k=>`${k}=${f(median(b.map(r=>r[k])))}`);
      const counts=['calls','accepted','overflow','members','groups','drops','early','deferred'].filter(k=>t[0]?.[k]!=null)
        .map(k=>`${k}=${t.map(r=>r[k]).join('/')}`);
      console.log(test,mode,...metrics,...counts);
      if(mode==='base')continue;
      for(const ref of mode==='hold'?['base','medium','bundled']:['base']){
      const a=rows(ref);
      const pct=b.map((r,i)=>100*(r.total/a[i].total-1));
      const delta=['total','mount','work','sync','clear','alloc'].filter(k=>k in b[0])
        .map(k=>`${k}=${f(median(b.map((r,i)=>r[k]-a[i][k])))}`);
      const byJob=jobs.map((_,i)=>f(median(pct.slice(i*5,i*5+5))));
      console.log({base:'delta',medium:'vsMedium',bundled:'vsBundled'}[ref],test,mode,f(median(pct)),pct.filter(x=>x<0).length,byJob.join('/'),...delta);
      }
    }
  }
  const mem=dirs.flatMap(d=>lines(d,'limited').map(l=>l.split(' ')));
  for(const mode of ['base','4096','16384','65536','131072']){
    const rows=mem.filter(r=>r[0]===mode);
    assert.equal(rows.length,3*dirs.length);
    console.log('memory',mode,...[2,3,4,5].map(i=>f(median(rows.map(r=>+r[i]/(i<4?1048576:2048))))));
  }
}
