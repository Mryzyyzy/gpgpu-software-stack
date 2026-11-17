#!/usr/bin/env python3
"""只读验证真正挂给guest的模型盘。不能只验证host目录后假设盘内文件相同。
临时dump仅用于SHA，退出自动删；不写模型盘、不读取网络/凭据。
"""
import argparse,hashlib,json,pathlib,subprocess,tempfile
ROOT=pathlib.Path(__file__).resolve().parents[1]
def sha(path):
 h=hashlib.sha256()
 with path.open('rb') as f:
  for b in iter(lambda:f.read(4<<20),b''):h.update(b)
 return h.hexdigest()
def verify(image):
 lock=json.loads((ROOT/'config/qwen-full-v1.json').read_text());results={}
 with tempfile.TemporaryDirectory(prefix='gpgpu-5b56-image-',dir='/tmp') as directory:
  for name in ('model.gpq','model.json','reference.bin','reference.json'):
   target=pathlib.Path(directory)/name
   r=subprocess.run(['debugfs','-R',f'dump /{name} {target}',str(image)],capture_output=True,text=True)
   assert r.returncode==0 and target.exists(),r.stderr
   actual={'bytes':target.stat().st_size,'sha256':sha(target)}
   assert actual==lock['profiles']['mixed']['files'][name],name;results[name]=actual
 return {'image_bytes':image.stat().st_size,'image_sha256':sha(image),'files':results}
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--image',type=pathlib.Path,required=True);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args()
 assert not a.output.exists();a.output.write_text(json.dumps(verify(a.image),ensure_ascii=False,indent=2)+'\n');print('5B56_IMAGE_VERIFY=PASS')
if __name__=='__main__':main()
