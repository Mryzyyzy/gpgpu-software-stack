"""启动仅属于本次演示的QEMU，业务走virtio-serial，串口日志独立保存。

数值模式用于严格参考验收，worker模式交给CLI/测试客户端。每次独立root
副本；模型盘只读，记录实际ELF/模块/内核/模型身份，不拿当前文件冒充旧run。
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tarfile
import time

CHAT=Path(__file__).resolve().parents[1]
STACK=CHAT.parent
WORK=STACK.parent
DEST=CHAT/'build/6-chat'


def sha(path):
    h=hashlib.sha256()
    with Path(path).open('rb') as f:
        for data in iter(lambda:f.read(4<<20),b''):h.update(data)
    return h.hexdigest()


class VM:
    def __init__(self, run_dir, profile='mixed', diagnostic=False, mode='worker', qemu_build='debug', queue_scheduling='idle'):
        if qemu_build not in ('debug','optimized'):
            raise ValueError('QEMU构建只能选择debug或optimized')
        if queue_scheduling not in ('idle','eager'):
            raise ValueError('队列调度只能选择idle或eager')
        if queue_scheduling=='eager' and qemu_build!='optimized':
            raise ValueError('eager续跑请使用已构建的optimized QEMU')
        if profile not in ('mixed','fp32') or mode not in ('worker','worker-verified','worker-snapshot','worker-tiny','short','long','prefix-1','prefix-2','prefix-4','profile-prefill','worker-causal','worker-verified-causal','long-causal','profile-causal','worker-pooled','worker-verified-pooled','launch-cache-test'):
            raise ValueError('不支持的运行模式')
        self.run=Path(run_dir).resolve();self.run.mkdir(parents=True,exist_ok=False)
        self.profile=profile;self.mode=mode;self.diagnostic=diagnostic
        suffix='-debug' if diagnostic else ''
        self.kernel=WORK/f'linux-7.2/build-gpgpu-4b0{suffix}/arch/x86/boot/bzImage'
        # 调试版保持原位置；优化版单独构建，不能在运行中覆盖已有QEMU。
        # 缺优化版明确报错，不静默退回-O0后让用户误以为正在测新路径。
        qemu_dir='build-inference' if qemu_build=='optimized' else 'build'
        self.qemu=WORK/f'qemu-camp-2026-exper-Mryzyyzy/{qemu_dir}/qemu-system-x86_64'
        if qemu_build=='optimized' and not self.qemu.is_file():
            raise FileNotFoundError('请先运行gpgpu-chat/scripts/构建推理优化QEMU.sh')
        self.root=DEST/f'rootfs{suffix}.ext2'
        self.disk=DEST/f'model-{profile}.ext2'
        worker_name={'worker-verified':'gpgpu-chat-worker-verified','worker-snapshot':'gpgpu-chat-worker-snapshot','worker-tiny':'gpgpu-chat-worker-tiny','worker-causal':'gpgpu-chat-worker-causal','worker-verified-causal':'gpgpu-chat-worker-verified-causal','worker-pooled':'gpgpu-chat-worker-pooled','worker-verified-pooled':'gpgpu-chat-worker-verified-pooled'}.get(mode,'gpgpu-chat-worker')
        self.worker=DEST/f'programs{suffix}/{worker_name}'
        self.module=DEST/f'module{suffix}/gpgpu_accel.ko'
        self.manifest=STACK/f'gpgpu-llm/build/6-chat/{profile}/chat-model.json'
        paths=[self.kernel,self.qemu,self.root,self.disk,self.worker,self.module,self.manifest,
               DEST/f'programs{suffix}/gpgpu-chat-numeric']
        if mode=='launch-cache-test':
            paths.append(DEST/f'programs{suffix}/gpgpu-launch-cache-guest')
        if mode in ('profile-prefill','profile-causal'):
            paths.extend([DEST/f'programs{suffix}/gpgpu-chat-numeric-profile',DEST/'chat-prefill-probe.bin'])
        if mode in ('long-causal','profile-causal'):
            paths.append(DEST/f'programs{suffix}/gpgpu-chat-numeric-causal')
        for p in paths:
            if not p.is_file():raise FileNotFoundError(f'请先部署阶段6镜像：{p}')
        config=self.kernel.parents[3]/'.config'
        cfg=config.read_text()
        if ('CONFIG_KASAN=y' in cfg)!=diagnostic or ('CONFIG_LOCKDEP=y' in cfg)!=diagnostic:
            raise ValueError('内核配置与诊断身份不符')
        shutil.copyfile(self.root,self.run/'rootfs.ext2')
        # 模型只读且每次部署原子替换。硬链接保留本轮真实inode，后续部署
        # 不会让旧run的路径指向新版镜像；跨文件系统时复制稀疏文件。
        try:os.link(self.disk,self.run/'model.ext2')
        except OSError:subprocess.run(['cp','--reflink=auto','--sparse=always',str(self.disk),str(self.run/'model.ext2')],check=True)
        self.port=self.run/'chat.sock'
        # AF_UNIX路径有长度上限，run目录需短而唯一，不用几百字符文件名。
        if len(str(self.port).encode())>100:raise ValueError('运行路径过长')
        self.command=[str(self.qemu),'-accel','tcg,thread=multi','-M','q35,hpet=off',
            '-global','q35-pcihost.pci-hole64-size=64G','-m','2G' if profile=='mixed' else '8G',
            '-smp','2','-nographic','-monitor','none','-no-reboot','-snapshot','-kernel',str(self.kernel),
            '-append',f'console=ttyS0 root=/dev/vda rw nokaslr chat_mode={mode}',
            '-drive',f'file={self.run}/rootfs.ext2,format=raw,if=none,id=rootfs',
            '-device','virtio-blk-pci,drive=rootfs','-drive',f'file={self.run}/model.ext2,format=raw,if=none,id=model,readonly=on',
            '-device','virtio-blk-pci,drive=model,addr=05.0',
            '-device','gpgpu,addr=04.0,vram_size=4G,experimental-gpuvm=on,experimental-replay=on,experimental-maintenance=on,experimental-access=on,experimental-vram=on,experimental-kernel-abi=on,compute-backend=fast,compute-native-rne=on'+(',x-queue-eager=on' if queue_scheduling=='eager' else ''),
            '-chardev',f'socket,id=chat,path={self.port},server=on,wait=off',
            '-device','virtio-serial-pci,addr=06.0','-device','virtserialport,chardev=chat,name=gpgpu.chat']
        source={}
        for folder in ('gpgpu-chat','gpgpu-llm','gpgpu-runtime','gpgpu-ops','gpgpu-accel','include'):
            for p in (STACK/folder).rglob('*'):
                if p.is_file() and not {'build','__pycache__'}&set(p.parts) and (p.suffix in ('.c','.h','.py','.sh','.json') or p.name=='Makefile'):
                    source[str(p.relative_to(STACK))]=sha(p)
        # 同时冻结实际设备实现；只记录软件栈不足以追溯fast数学路径。
        device_source={str(p.relative_to(WORK)):sha(p) for p in
                       (WORK/'qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu').glob('*')
                       if p.is_file() and p.suffix in ('.c','.h')}
        self.identity={'format':'gpgpu-chat-run-v1','command':self.command,'mode':mode,'diagnostic':diagnostic,'qemu_build':qemu_build,'queue_scheduling':queue_scheduling,
             'source':source,'device_source':device_source,'artifacts':{str(p.relative_to(WORK)):sha(p) for p in paths},
             'kernel_config_sha256':sha(config),'created_unix_ns':time.time_ns(),
             'host_cpu':next(x.split(':',1)[1].strip() for x in Path('/proc/cpuinfo').read_text().splitlines() if x.startswith('model name')),
             'host_affinity':sorted(os.sched_getaffinity(0)),'host_load':os.getloadavg(),
             'guest_vcpus':2,'guest_ram_gib':2 if profile=='mixed' else 8,'profile':profile}
        self.identity['root_snapshot_sha256']=sha(self.run/'rootfs.ext2')
        self.identity['model_snapshot_sha256']=sha(self.run/'model.ext2')
        # 运行时可能还未commit。只存SHA不足以找回被随后编辑的旧代码，
        # 因此另外保存源码快照；它和大型产物一样留run，不纳入业务协议。
        archive=self.run/'source.tar.gz'
        with tarfile.open(archive,'w:gz') as bundle:
            for relative,expected in source.items():
                p=STACK/relative
                if sha(p)!=expected:raise RuntimeError('启动快照期间源码发生变化')
                bundle.add(p,arcname='gpgpu-software-stack/'+relative,recursive=False)
            for relative,expected in device_source.items():
                p=WORK/relative
                if sha(p)!=expected:raise RuntimeError('启动快照期间设备源码发生变化')
                bundle.add(p,arcname=relative,recursive=False)
        self.identity['source_archive_sha256']=sha(archive)
        self.save_identity()
        self.log=(self.run/'guest.log').open('xb')
        self.started=time.monotonic()
        self.proc=subprocess.Popen(self.command,stdin=subprocess.DEVNULL,stdout=self.log,stderr=subprocess.STDOUT)

    def save_identity(self):
        (self.run/'attempt.json').write_text(json.dumps(self.identity,ensure_ascii=False,indent=2)+'\n')

    def connect(self, timeout=120):
        deadline=time.monotonic()+timeout
        while time.monotonic()<deadline:
            if self.proc.poll() is not None:raise RuntimeError('QEMU已退出，请查看guest.log')
            sock=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM)
            try:sock.connect(str(self.port));return sock
            except (FileNotFoundError,ConnectionRefusedError):sock.close();time.sleep(0.1)
        raise TimeoutError('QEMU聊天端口未建立')

    def wait_numeric(self, timeout):
        # wait4只统计这个QEMU子进程，不把其他实验的峰值RSS混进来。
        deadline=time.monotonic()+timeout
        while time.monotonic()<deadline:
            pid,status,usage=os.wait4(self.proc.pid,os.WNOHANG)
            if pid:
                self.proc.returncode=os.waitstatus_to_exitcode(status)
                self.identity.update(exit_code=self.proc.returncode,maxrss_kib=usage.ru_maxrss,
                    user_seconds=usage.ru_utime,system_seconds=usage.ru_stime,seconds=time.monotonic()-self.started)
                self.log.flush();self.identity['log_sha256']=sha(self.run/'guest.log');self.save_identity()
                text=(self.run/'guest.log').read_bytes().decode(errors='replace').replace('\r','')
                if self.proc.returncode or '\n6_GUEST_RESULT=0\n' not in text:
                    raise RuntimeError('guest数值测试未正常通过')
                if any(s in text for s in ('6_NUMERIC_FAIL','6_FIRST_MISMATCH','BUG:','KASAN:','Kernel panic','WARNING:')):
                    raise RuntimeError('guest出现数值或内核诊断错误')
                return text
            time.sleep(0.2)
        self.identity.update(outcome='TIMEOUT',budget_seconds=timeout)
        self.save_identity()
        raise TimeoutError('数值组耗尽预先冻结预算')

    def close(self):
        if self.proc.returncode is None:
            self.proc.terminate()
            deadline=time.monotonic()+10
            while self.proc.returncode is None:
                pid,status,usage=os.wait4(self.proc.pid,os.WNOHANG)
                if pid:
                    self.proc.returncode=os.waitstatus_to_exitcode(status)
                    self.identity.update(maxrss_kib=usage.ru_maxrss,user_seconds=usage.ru_utime,system_seconds=usage.ru_stime)
                elif time.monotonic()>deadline:
                    self.proc.kill();pid,status,usage=os.wait4(self.proc.pid,0)
                    self.proc.returncode=os.waitstatus_to_exitcode(status)
                    self.identity.update(maxrss_kib=usage.ru_maxrss,user_seconds=usage.ru_utime,system_seconds=usage.ru_stime)
                else:time.sleep(0.1)
        self.log.close()
        self.identity.update(exit_code=self.proc.returncode,seconds=time.monotonic()-self.started,
                             log_sha256=sha(self.run/'guest.log'))
        self.save_identity()
