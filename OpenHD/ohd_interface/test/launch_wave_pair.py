import os,subprocess as sp,time,socket,sys
role,local,remote=sys.argv[1:]
name="wave-test-"+str(os.getpid())
with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as backend:
 backend.bind((local,38942))
 backend.connect((remote,38942))
 os.environ['OPENHD_PREMIUM_CERT']=os.path.abspath(role+'.ohdcert')
 with sp.Popen(['./openhd-wave','--protected',name,role,os.path.abspath('lab.so')],stdin=backend) as daemon:
  try:
   time.sleep(.15)
   sp.run(['./test_wave',name,role],timeout=18,check=True)
  finally:
   daemon.terminate()
