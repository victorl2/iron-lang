import os,sys,subprocess,shutil,pathlib,re
from pathlib import Path
root=Path(os.environ['ProgramFiles'])/'LLVM/bin'
pe=[root/'lldb-dap.exe', root/'liblldb.dll']
while pe:
 f=pe.pop(0)
 res=subprocess.check_output(['dumpbin','/dependents',str(f)],text=True,errors='replace')
 print(str(f),res,flush=True)
print('PY',sorted(str(x) for root in [Path('C:/hostedtoolcache/windows/Python'),Path('C:/Program Files')] for x in root.glob('*/x64/python*.dll')),flush=True)
print('SYSTEM',sys.version,os.environ.get('PATH'),flush=True)
