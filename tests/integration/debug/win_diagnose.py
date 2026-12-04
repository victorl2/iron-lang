import os,sys,subprocess,threading,time,shutil,pathlib
where=pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0,str(where/'src/debug'))
from iron_dap import find_adapter, windows_python_problem
from dap_client import Client
proxy=str(where/'src/debug/iron_dap.py')
notes=[]
backend=find_adapter(notes=notes)
print('PYTHON',sys.executable,'BACKEND',backend,'NOTES',notes,flush=True)
def check(label,args):
 print('START',label,args,flush=True)
 c=Client(args)
 try:
  seq=c.send('initialize',{'clientID':'iron-test','adapterID':'iron','linesStartAt1':True,'columnsStartAt1':True,'pathFormat':'path'})
  print(label,c.response(seq,'initialize',timeout=12),flush=True)
 except Exception as e:
  print(label,'FAILED',repr(e),'poll',c.p.poll(),flush=True)
 finally:
  if c.p.poll() is None:subprocess.run(['taskkill','/f','/t','/pid',str(c.p.pid)],capture_output=True)
  c.p.wait(5)
sample=[('missing-live',[sys.executable,proxy,'--adapter','missing-iron-backend']),('auto',[sys.executable,proxy])]
if backend:sample.append(('direct-backend',backend[1]))
if len(sys.argv)>1:sample=[('cli-missing-live',[sys.argv[1],'dap','--adapter','missing-iron-backend']),('cli-auto',[sys.argv[1],'dap'])]
ts=[threading.Thread(target=check,args=v) for v in sample]
for t in ts:t.start()
for t in ts:t.join()
