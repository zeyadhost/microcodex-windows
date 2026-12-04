import concurrent.futures,gzip,json,os,re,subprocess,tempfile,time
from pathlib import Path
import sys
sys.path.insert(0,str(Path(__file__).parent))
from run_wcxb import norm_pred
root=Path('C:/Users/Administrator/repos/article-extraction-benchmark');cli='C:/Users/Administrator/repos/microcodex/build/webfetch-cli.exe'
gt=json.load(open(root/'ground-truth.json',encoding='utf8'))
def one(item):
 k,v=item;hp=root/'html'/(k+'.html.gz')
 try:
  html=gzip.open(hp,'rt',encoding='utf-8',errors='replace').read();fp=Path(tempfile.gettempdir())/('sh-'+k+'.html');fp.write_text(html,encoding='utf-8')
  env=os.environ.copy();env['PATH']=r'C:\tools\msys64\ucrt64\bin;C:\tools\msys64\usr\bin;'+env.get('PATH','')
  cp=subprocess.run([cli,'--html-file',str(fp),v['url']],capture_output=True,text=True,encoding='utf-8',errors='replace',timeout=10,env=env)
  return k,{'articleBody':norm_pred(cp.stdout if cp.returncode==0 else '')}
 except Exception:return k,{'articleBody':''}
st=time.time();out={}
with concurrent.futures.ThreadPoolExecutor(16) as ex:
 for k,v in ex.map(one,gt.items()):out[k]=v
pred={'version':'microcodex-local','output':out}
(root/'output'/'microcodex.json').write_text(json.dumps(pred,ensure_ascii=False),encoding='utf8')
print('wrote',len(out),'seconds',round(time.time()-st,1))
