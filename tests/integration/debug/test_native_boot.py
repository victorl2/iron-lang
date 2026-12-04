import sys
from dap_client import Client
c=Client(['build/iron.exe','dap'])
try:
 r=c.response(c.send('initialize', {'adapterID':'iron'}), 'initialize', timeout=10)
 print(sys.executable,r,flush=True)
 if sys.argv[1]=='missing':
  assert r['success'] is False and '0xC0000135' in r['message'],r
 else:
  assert r['success'] is True,r
finally:
 c.p.stdin.close()
 c.p.wait(timeout=10)
