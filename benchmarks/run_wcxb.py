import argparse,concurrent.futures,gzip,json,os,re,subprocess,tempfile,time
from collections import Counter,defaultdict
from pathlib import Path

def norm_pred(text):
 text=re.sub(r'!\[[^\]]*\]\([^)]*\)',' ',text)
 text=re.sub(r'\[([^\]]+)\]\((?:https?://[^)\s]+|[^)]*)\)',r'\1',text)
 text=re.sub(r'<[^>]+>',' ',text)
 return text

def toks(x):return re.findall(r'\w+',x.lower())
def f1(pred,ref):
 a=Counter(toks(pred));b=Counter(toks(ref))
 if not b:return (1,1,1) if not a else (0,0,0)
 if not a:return (0,0,0)
 o=sum((a&b).values());p=o/sum(a.values());r=o/sum(b.values());return (p,r,2*p*r/(p+r) if p+r else 0)

def one(job):
 id,html_path,url,cli,tmpdir=job
 try:
  html=gzip.open(html_path,'rt',encoding='utf-8',errors='replace').read()
  fp=Path(tmpdir)/(id+'.html');fp.write_text(html,encoding='utf-8')
  env=os.environ.copy();env['PATH']=r'C:\tools\msys64\ucrt64\bin;C:\tools\msys64\usr\bin;'+env.get('PATH','')
  cp=subprocess.run([cli,'--html-file',str(fp),url],capture_output=True,text=True,encoding='utf-8',errors='replace',timeout=10,env=env)
  return id,norm_pred(cp.stdout if cp.returncode==0 else ''),cp.returncode
 except Exception:return id,'',1

def main():
 ap=argparse.ArgumentParser();ap.add_argument('--root',default='C:/Users/Administrator/repos/web-content-extraction-benchmark');ap.add_argument('--split',default='test');ap.add_argument('--limit',type=int);ap.add_argument('--workers',type=int,default=12);a=ap.parse_args()
 root=Path(a.root);cli='C:/Users/Administrator/repos/microcodex/build/webfetch-cli.exe'
 gtfiles=sorted((root/a.split/'ground-truth').glob('*.json'))
 if a.limit:gtfiles=gtfiles[:a.limit]
 jobs=[]
 for gf in gtfiles:
  d=json.load(open(gf,encoding='utf-8'));id=gf.stem;jobs.append((id,root/a.split/'html'/(id+'.html.gz'),d.get('url','https://example.com/'),cli,tempfile.gettempdir()))
 st=time.time();pred={};rcs=Counter()
 with concurrent.futures.ThreadPoolExecutor(a.workers) as ex:
  for id,text,rc in ex.map(one,jobs):pred[id]=text;rcs[rc]+=1
 rows=[];types=defaultdict(list)
 for gf in gtfiles:
  id=gf.stem;d=json.load(open(gf,encoding='utf-8'));gt=d['ground_truth'];p,r,f=f1(pred.get(id,''),gt.get('main_content','') or '')
  pt=d.get('_internal',{}).get('page_type',{}).get('primary','article');pt='collection' if pt=='category' else pt
  rows.append((id,pt,p,r,f));types[pt].append((p,r,f))
 n=len(rows);ap=sum(x[2] for x in rows)/n;ar=sum(x[3] for x in rows)/n;af=sum(x[4] for x in rows)/n
 print('overall',n,'precision',round(ap,4),'recall',round(ar,4),'f1',round(af,4),'seconds',round(time.time()-st,1),'rc',dict(rcs))
 for pt,xs in sorted(types.items()):print(pt,len(xs),round(sum(x[2] for x in xs)/len(xs),4))
 out=Path('C:/Users/Administrator/repos/microcodex/benchmarks/results/wcxb-'+a.split+'-microcodex.json')
 out.parent.mkdir(exist_ok=True);out.write_text(json.dumps({'overall':{'precision':ap,'recall':ar,'f1':af},'rows':rows},ensure_ascii=False),encoding='utf8')
if __name__ == "__main__":
 main()
