#!/usr/bin/env python3
"""5A-5/6受控C->RV32包登记：同一固定工具链，无运行时重定位。

每算子单独编译，避免把所有算子塞成一个大包；核对正文、常量、反汇编和
静态栈报告。--update仅用于有意更新登记机器码，不自动接受新工具链版本。
"""
import argparse, hashlib, json, pathlib, struct, subprocess
OPS=pathlib.Path(__file__).resolve().parents[1]
ROOT=OPS.parent.parent
OUT=OPS/'build/stream'
OUT.mkdir(parents=True,exist_ok=True)
p=argparse.ArgumentParser();p.add_argument('--update',action='store_true');a=p.parse_args()
lock=json.loads((OPS/'config/rv32-toolchain-v1.json').read_text())
for cmd,key in (('riscv64-linux-gnu-gcc','gcc'),('riscv64-linux-gnu-objdump','objdump')):
    assert subprocess.check_output([cmd,'--version'],text=True).splitlines()[0]==lock[key]
names={14:'qmat',15:'online',16:'gate',17:'silu',18:'multiply',19:'argmax_merge'}
allowed=set('lw sw lb lbu lh lhu sb sh lui auipc add sub addi slt sltu slti sltiu xor xori or ori and andi sll slli srl srli sra srai mul divu remu beq bne blt bge bltu bgeu jal jalr flw fsw fadd.s fsub.s fmul.s fdiv.s fsqrt.s fmv.w.x fmv.x.w fsgnj.s fsgnjn.s fsgnjx.s feq.s flt.s fle.s fcvt.w.s fcvt.s.w'.split())
text='/* 自动生成：build_stream.py；固定工具链产生的5A-5/6正文+只读常量。 */\n'
manifest={}
for id,name in names.items():
    elf=OUT/(name+'.elf')
    subprocess.run(['riscv64-linux-gnu-gcc','-nostdlib','-static','-march=rv32imf','-mabi=ilp32f',
        '-mno-relax','-mcmodel=medany','-msmall-data-limit=0','-O2','-ffreestanding',
        '-ffp-contract=off','-fstack-usage',f'-DOP={id}',
        '-Wl,-T,'+str(OPS/'kernels/math.ld')+',--no-relax,--build-id=none',
        str(OPS/'kernels/operator-entry.S'),str(OPS/'kernels/stream-v1.c'),'-o',str(elf)],check=True)
    dis=subprocess.check_output(['riscv64-linux-gnu-objdump','-d','-M','no-aliases',str(elf)],text=True)
    (OUT/(name+'.dis')).write_text(dis)
    for line in dis.splitlines():
        parts=line.split('\t')
        if len(parts)>=3 and parts[0].strip().endswith(':'):
            inst=parts[2].split()[0]
            # ebreak由入口结束，0指令用于数据相关错误，二者不是压缩指令。
            assert (len(parts[1].strip())==8 and inst in allowed|{'ebreak'}) or parts[1].strip()=='00000000',line
    assert 'R_RISCV' not in subprocess.check_output(['riscv64-linux-gnu-objdump','-r',str(elf)],text=True)
    usage=(OUT/(name+'.elf-stream-v1.su')).read_text()
    # 源码无递归/间接调用；所有函数帧相加为保守上界，不只取单帧最大值。
    assert all(line.split('\t')[-1]=='static' for line in usage.splitlines()),usage
    stack=sum(int(line.split('\t')[-2]) for line in usage.splitlines())
    assert stack<=1024,(name,usage)
    binary=OUT/(name+'.bin')
    subprocess.run(['riscv64-linux-gnu-objcopy','-O','binary',str(elf),str(binary)],check=True)
    data=binary.read_bytes();data+=bytes((-len(data))%4)
    assert len(data)+64<=4096,(name,len(data))
    binary.write_bytes(data)
    words=struct.unpack('<'+'I'*(len(data)//4),data)
    text+=f'static const uint32_t gpgpu_body_{name.replace("-","_")}[] = {{\n'
    for start in range(0,len(words),4):text+='    '+', '.join(f'0x{x:08x}U' for x in words[start:start+4])+',\n'
    text+='};\n'
    manifest[str(id)]={'name':name,'body_bytes':len(data),'body_sha256':hashlib.sha256(data).hexdigest(),'stack_upper':stack}
target=OPS.parent/'include/compute/gpgpu_stream_bodies.h'
mirror=ROOT/'qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_stream_bodies.h'
if a.update:target.write_text(text);mirror.write_text(text)
else:assert target.read_text()==text and mirror.read_bytes()==target.read_bytes()
# 机器码登记与ABI表共同更新；不能只提高capability而漏掉正文身份。
registry_path=OPS/'config/kernel-registry-v1.json'
registry=json.loads(registry_path.read_text())
new_entries=[]
for id,name in names.items():
    body=(OUT/(name+'.bin')).read_bytes()
    header=struct.pack('<IIHHIIIII',0x0400006f,0x4b504747,1,0,64,64+len(body),id,0x100+id,0)+bytes(32)
    item={'id':id,'name':name,'schema':0x100+id,'package_bytes':64+len(body),
          'sha256':hashlib.sha256(header+body).hexdigest(),'builtin':True,'fast':True,
          'body_file':'stream/'+name+'.bin','stack_bytes':4096,'stack_upper':manifest[str(id)]['stack_upper']}
    if id==14:item['address_masks']=[0x8b,0x8f]
    else:item['address_mask']=0x8f if id==15 else 0x85 if id==17 else 0x87
    new_entries.append(item)
if a.update:
    registry['entries']=[item for item in registry['entries'] if item['id']<14]+new_entries
    registry_path.write_text(json.dumps(registry,ensure_ascii=False,indent=2)+'\n')
else:assert [item for item in registry['entries'] if item['id']>=14]==new_entries
(OUT/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
print('5A56_RV32=PASS',json.dumps(manifest))
