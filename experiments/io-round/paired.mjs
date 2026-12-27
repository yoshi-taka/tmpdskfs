import fs from 'node:fs';
import assert from 'node:assert/strict';
const dir=process.argv[2];
const med=a=>{const b=a.toSorted((x,y)=>x-y);return (b[Math.floor((b.length-1)/2)]+b[Math.floor(b.length/2)])/2};
const f=x=>x.toFixed(2);
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  console.log(arch);
  const samples=[1,2,3,4].map(i=>{
    const all=fs.readFileSync(`${dir}/${arch}-${i}/data.jsonl`,'utf8').trim().split('\n').map(JSON.parse);
    assert.equal(all.length,280);
    const rows=all.filter(r=>!r.trace);
    assert.equal(rows.length,270);
    return Array.from({length:5},(_,j)=>(mode,test)=>{
      const found=rows.filter(r=>r.test===test&&r.mode===mode&&r.rep===j+1);
      assert.equal(found.length,1);
      return found[0];
    });
  });
  for(const test of ['0','1','501','4096','16384','half','churn','tar','ci']){
    for(const ref of ['base','bundled']){
      for(const k of ['create','total']){
        const diff=get=>100*(get('candidate',test)[k]/get(ref,test)[k]-1);
        const all=samples.flat().map(diff);
        const runners=samples.map(rows=>med(rows.map(diff)));
        assert(all.every(Number.isFinite));
        console.log(test,ref,k,f(med(all)),all.filter(x=>x<0).length,runners.map(f).join(','));
      }
    }
  }
}
