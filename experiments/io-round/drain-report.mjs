import fs from 'node:fs';
import assert from 'node:assert/strict';
const root=process.argv[2];
const median=xs=>{
  assert(xs.length&&xs.every(Number.isFinite));
  const s=xs.toSorted((a,b)=>a-b);
  return (s[(s.length-1)>>1]+s[s.length>>1])/2;
};
const fmt=x=>+x.toFixed(4);
const modes=['base','shared','index','lean','quiet','fast','auto','bundled','rc','ext4','tmpfs'];
const refs={shared:['base'],index:['shared'],lean:['index'],quiet:['index'],fast:['quiet','lean','shared'],auto:['fast','shared','base','bundled']};
const initial=process.argv[3]==='initial';
if(!initial){
  modes.splice(7,0,'stamp','safe','locked');
  refs.stamp=['auto'];
  refs.safe=['auto','shared','bundled','base'];
  refs.locked=['safe','shared','bundled','base'];
}
const read=(dir,file)=>fs.readFileSync(`${root}/${dir}/${file}`,'utf8').trim().split('\n');
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const dirs=fs.readdirSync(root).filter(d=>d.match(/^(.*)-\d+$/)?.[1]===arch).sort();
  assert.equal(dirs.length,4);
  const jobs=dirs.map(d=>{
    const rows=read(d,'data.jsonl').map(JSON.parse);
    const map=new Map(rows.map(r=>[[r.test,r.mode,r.rep,+r.trace].join(),r]));
    assert.equal(rows.length,initial?496:640);
    assert.equal(map.size,rows.length);
    for(const r of rows){
      if(modes.indexOf(r.mode)<modes.indexOf('bundled')&&!['tar','ci'].includes(r.test)){
        const expected=({half:2523136,churn:0,4096:40960000})[r.test]??5042176;
        if(r.alloc!==expected){
          console.log('allocation-failure',d,r.test,r.mode,r.rep,r.trace,r.alloc,expected);
          if(!initial&&r.test==='4096')continue;
          assert(initial&&r.mode==='auto'&&['half','churn'].includes(r.test),JSON.stringify(r));
        }
      }
    }
    return (test,m,i,t=0)=>{
      const r=map.get([test,m,i,t].join());
      assert(r,`${d} ${test} ${m} ${i}`);
      return r;
    };
  });
  console.log(arch);
  for(const test of ['501','half','churn','edit','read','4096','tar','ci']){
    const rows=m=>jobs.flatMap(get=>[1,2,3,4,5].map(i=>get(test,m,i)));
    for(const mode of modes){
      const b=rows(mode),t=modes.indexOf(mode)<modes.indexOf('bundled')?jobs.map(get=>get(test,mode,5,1)):[];
      const metrics=['total','create','unlink','pack','syncfs','backing','alloc'].filter(k=>k in b[0])
        .map(k=>`${k}=${fmt(median(b.map(r=>r[k])))}`);
      const counters=['calls','members','groups','gone','early_calls','time_dirty','alloc_ns','scan_ns','collect_ns','put_ns'].filter(k=>t[0]?.[k]!=null)
        .map(k=>k.endsWith('_ns')?`${k.slice(0,-3)}_ms=${fmt(median(t.map(r=>r[k]))/1e6)}`:`${k}=${t.map(r=>r[k]).join('/')}`);
      console.log(test,mode,...metrics,...counters);
      for(const ref of refs[mode]??[]){
        const a=rows(ref);
        const pct=b.map((r,i)=>100*(r.total/a[i].total-1));
        const delta=['total','create','unlink','pack','syncfs','backing'].filter(k=>k in b[0])
          .map(k=>`${k}=${fmt(median(b.map((r,i)=>r[k]-a[i][k])))}`);
        const byJob=jobs.map((_,i)=>fmt(median(pct.slice(i*5,i*5+5))));
        console.log('delta',test,mode,ref,fmt(median(pct)),pct.filter(x=>x<0).length,byJob.join('/'),...delta);
      }
    }
  }
}
