
import json,subprocess,sys,time
js=open(sys.argv[1]).read(); img=open(sys.argv[2],"rb").read()
q=json.dumps({"correction":True,"height":0,"orientation":1,"languages":["en-US"]}).encode()
p=subprocess.Popen(["/usr/bin/osascript","-l","JavaScript","-e",js],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
try:
  for i in range(3):
    t=time.time()
    for m in (q,img): p.stdin.write(b"%012d"%len(m)+m)
    p.stdin.flush(); n=p.stdout.read(12); print(i,n,p.stdout.read(int(n))[:400],round(time.time()-t,2),flush=True)
except Exception as e: print("ERR",repr(e))
try: p.stdin.close()
except Exception: pass
print("exit",p.wait(),p.stderr.read().decode()[:1500])
