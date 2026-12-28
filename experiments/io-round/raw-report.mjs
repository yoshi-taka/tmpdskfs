import fs from 'node:fs';
import assert from 'node:assert/strict';
const root=process.argv[2];
const med=a=>{
  assert(a.length&&a.every(Number.isFinite));
  const x=a.toSorted((a,b)=>a-b);
  return (x[(x.length-1)>>1]+x[x.length>>1])/2;
};
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const dirs=fs.readdirSync(root).filter(d=>d.match(/^(.*)-\d+$/)?.[1]===arch).sort();
  const jobs=dirs.map(d=>{
    const rows=fs.readFileSync(`${root}/${d}/data.jsonl`,'utf8').trim().split('\n').map(JSON.parse);
    const map=new Map(rows.map(r=>[[r.mode,r.job,r.pass,r.rep].join(),r.iops]));
    assert.equal(map.size,rows.length);
    assert.equal(rows.length,96);
    return map;
  });
  assert(jobs.length>=2);
  console.log(arch);
  for(const job of ['write','randwrite'])for(const pass of ['fresh','overwrite']){
    const rows=m=>jobs.flatMap(j=>[1,2,3].map(n=>j.get([m,job,pass,n].join())));
    const modes=['ext4','base','fix','rawbase','rawfix','skip','pipe','tmpfs'];
    console.log(job,pass,...modes.map(m=>`${m}=${Math.round(med(rows(m)))}`));
    for(const [m,ref] of [['base','ext4'],['fix','base'],['rawfix','rawbase'],['skip','fix'],['pipe','fix'],['pipe','ext4']]){
      const a=rows(ref),b=rows(m);
      const p=b.map((v,i)=>100*(v/a[i]-1));
      console.log(m,ref,med(p).toFixed(2),jobs.map((_,i)=>med(p.slice(i*3,i*3+3)).toFixed(2)).join('/'));
    }
  }
}
