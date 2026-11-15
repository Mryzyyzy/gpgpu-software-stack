#!/usr/bin/env python3
"""受控RV32包生成器：无RVC/链接松弛，正文不超过4KiB，无外部重定位。

登记的是完整机器码而非PC或哈希猜测。生成物也进入版本库；check模式重新
汇编并逐字比较，能发现源码、工具链和登记表发生漂移。单线程包栈用量为0。
"""
import argparse, pathlib, subprocess, struct, hashlib, json
OPS = pathlib.Path(__file__).resolve().parents[1]
ROOT = OPS.parent.parent
OUT = OPS / 'build/rv32'
OUT.mkdir(parents=True, exist_ok=True)
parser = argparse.ArgumentParser()
parser.add_argument('--update', action='store_true')
args = parser.parse_args()
text = '/* 自动生成：见gpgpu-ops/tests/build_kernels.py；禁止手改机器码。 */\n'
manifest = {}
allowed = {'lw','flw','fsw','fadd.s','fmul.s','fmv.w.x','addi','bne','bltu','mul','slli','add','ebreak'}
for name in ('vector-add', 'gemm'):
    obj, binary = OUT / (name+'.elf'), OUT / (name+'.bin')
    # 汇编阶段仍有本地分支重定位；先静态链接解析，再检查最终ELF无重定位。
    subprocess.run(['riscv64-linux-gnu-gcc','-nostdlib','-static','-march=rv32imf','-mabi=ilp32f','-mno-relax','-Wl,-Ttext=0,--no-relax,--build-id=none',str(OPS/'kernels'/f'{name}.S'),'-o',str(obj)], check=True)
    dis = subprocess.check_output(['riscv64-linux-gnu-objdump','-d','-M','no-aliases',str(obj)], text=True)
    (OUT/(name+'.dis')).write_text(dis)
    for line in dis.splitlines():
        parts = line.split('\t')
        if len(parts) >= 3 and parts[0].strip().endswith(':'):
            assert parts[2].split()[0] in allowed, line
    rel = subprocess.check_output(['riscv64-linux-gnu-objdump','-r',str(obj)],text=True)
    assert 'R_RISCV' not in rel, rel
    subprocess.run(['riscv64-linux-gnu-objcopy','-O','binary','-j','.text',str(obj),str(binary)],check=True)
    data = binary.read_bytes()
    assert len(data)%4==0 and len(data)+64<=4096
    words = struct.unpack('<'+'I'*(len(data)//4),data)
    cname = name.replace('-','_')
    text += f'static const uint32_t gpgpu_body_{cname}[] = {{\n'
    for i in range(0,len(words),4):
        text += '    '+', '.join(f'0x{x:08x}U' for x in words[i:i+4])+',\n'
    text += '};\n'
    manifest[name] = {'body_bytes':len(data),'body_sha256':hashlib.sha256(data).hexdigest(),'stack_bytes':0,'isa':'rv32imf, no RVC, no relaxation'}
target=OPS.parent/'include/compute/gpgpu_kernel_bodies.h'
if args.update:
    target.write_text(text)
    (ROOT/'qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_kernel_bodies.h').write_text(text)
else:
    assert target.read_text()==text, '登记机器码与受控汇编产物不同'
    assert target.read_bytes()==(ROOT/'qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu_kernel_bodies.h').read_bytes()
(OUT/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
print('RV32_PACKAGES=PASS stack=0')

# 数学C入口单独构建成普通RV32程序；保留栈报告、最终反汇编和工具链身份。
# 不准出现未登记libgcc调用、RVC、运行时动态重定位或无界栈。
elf=OUT/'math.elf'
subprocess.run(['riscv64-linux-gnu-gcc','-nostdlib','-static','-march=rv32imf','-mabi=ilp32f',
    '-mno-relax','-mcmodel=medany','-msmall-data-limit=0','-O2','-ffreestanding',
    '-ffp-contract=off','-fstack-usage','-Wl,-T,'+str(OPS/'kernels/math.ld')+',--no-relax,--build-id=none',
    str(OPS/'kernels/math-entry.S'),str(OPS/'kernels/math-v1.c'),'-o',str(elf)],check=True)
dis=subprocess.check_output(['riscv64-linux-gnu-objdump','-d','-M','no-aliases',str(elf)],text=True)
math_allowed=allowed|{'auipc','jalr','jal','fsub.s','fdiv.s','fcvt.s.w','fcvt.w.s','fle.s',
    'flt.s','fmv.x.w','fsgnj.s','fsgnjn.s','beq','bgeu','lui','srli'}
for line in dis.splitlines():
    parts=line.split('\t')
    if len(parts)>=3 and parts[0].strip().endswith(':'):
        assert len(parts[1].strip())==8 and parts[2].split()[0] in math_allowed,line
(OUT/'math.dis').write_text(dis)
assert 'R_RISCV' not in subprocess.check_output(['riscv64-linux-gnu-objdump','-r',str(elf)],text=True)
usage=(OUT/'math.elf-math-v1.su').read_text()
assert all(line.split('\t')[1:]==['0','static'] for line in usage.splitlines()),usage
subprocess.run(['riscv64-linux-gnu-objcopy','-O','binary',str(elf),str(OUT/'math.bin')],check=True)
(OUT/'toolchain.txt').write_text(subprocess.check_output(['riscv64-linux-gnu-gcc','--version'],text=True))
assert (OUT/'math.bin').stat().st_size<=4096
print('RV32_MATH=PASS stack=0 whitelist=checked')

lock=json.loads((OPS/'config/rv32-toolchain-v1.json').read_text())
for command,key in (('riscv64-linux-gnu-gcc','gcc'),('riscv64-linux-gnu-objdump','objdump')):
    assert subprocess.check_output([command,'--version'],text=True).splitlines()[0]==lock[key], '工具链版本变化，先重新审查白名单/数值，再显式更新锁文件'
assert hashlib.sha256((OUT/'math.bin').read_bytes()).hexdigest()==lock['math_sha256']
assert lock['stack_bytes']==0
print('RV32_TOOLCHAIN_LOCK=PASS')
