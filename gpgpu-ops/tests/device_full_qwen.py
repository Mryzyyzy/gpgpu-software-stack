#!/usr/bin/env python3
"""完整模型新增机制门禁：native RNE三路位级、IEEE边界、恢复与GPU归约。
只用真实QTest descriptor/GPUVM；原17题和旧fixture不修改。
"""
import pathlib,struct,random,time,json,csv,hashlib,argparse
import device_compute as base
from device_stream import prepare,package as stream_package

def package(id):
    if id!=19:return stream_package(id)
    body=(base.OPS/'build/stream/argmax_merge.bin').read_bytes()
    return struct.pack('<IIHHIIIII',0x0400006f,0x4b504747,1,0,64,64+len(body),19,0x113,0)+bytes(32)+body

def matrix(fmt,k,n,accumulate=False):
    rng=random.Random(8192+fmt*100+k+n)
    av=[base.f32(rng.uniform(-3,3)) for _ in range(k)]
    p=[0,0,0,0,(n<<32)|1,(fmt<<32)|k,2|int(accumulate),0]
    if fmt==1:w=base.floats([base.f32(rng.uniform(-2,2)) for _ in range(k*n)]);scale={}
    elif fmt==2:w=struct.pack('<'+'H'*(k*n),*[struct.unpack('<I',base.floats([rng.uniform(-2,2)]))[0]>>16 for _ in range(k*n)]);scale={}
    else:
        assert k%32==0
        codes=[rng.randint(-7,7)&15 for _ in range(k*n)]
        w=bytes(codes[i]|codes[i+1]<<4 for i in range(0,len(codes),2));scale={2:base.floats([base.f32(rng.uniform(0.01,0.3)) for _ in range(n*(k//32))])}
    return dict(id=14,slots=p,inputs={0:base.floats(av),1:w,3:base.floats([0.125]*n),**scale},expected={3:[0]*n})


def multirow_numeric():
    """六个多行小形状补门禁：三格式，各自覆盖C覆盖写与C+=。

    native按4列分批，因此N=7必须每行经历4列整批和3列尾批；M=3
    则要求跨行后清preload、重新接受下一行A，不能把第一行缓存用于全矩阵。
    F32/BF16的K=33另覆盖非128整批尾部；INT4的K=64满足native的group32
    对齐入口，确保本用例确实选择批量分支，而非因shape退回scalar。

    A各行使用不同的确定性二进制分数，初始C的21项也各不相同；开关
    ACCUMULATE只改变flags，W/A/C字节保持相同。以真实RV32 builtin输出
    作位级基准，比较fast scalar和fast native的全部21个输出，不用容差。
    每条实现独立建QTest设备，CPU只准备输入和比较结果，不参与设备计算。
    """
    m, n = 3, 7
    rows = []
    overwrite_outputs = {}
    for fmt, k in ((1, 33), (2, 33), (6, 64)):
        for accumulate in (False, True):
            case = matrix(fmt, k, n, accumulate)
            if fmt == 6:
                # 明确覆盖INT4 native；matrix默认仍保留逐K scale-off基线。
                case['slots'][6] |= 4
            case['slots'][4] = (n << 32) | m
            a = [base.f32((-1 if row == 1 else 1) *
                         ((row + 1) / 4 + (((z * (row + 1)) % 13) - 6) / 32))
                 for row in range(m) for z in range(k)]
            initial_c = [base.f32((row + 1) * 8 + (col + 1) / 8)
                         for row in range(m) for col in range(n)]
            case['inputs'][0] = base.floats(a)
            case['inputs'][3] = base.floats(initial_c)
            case['expected'][3] = [0] * (m * n)
            assert len({case['inputs'][0][row * k * 4:(row + 1) * k * 4]
                        for row in range(m)}) == m
            assert len(set(initial_c)) == m * n
            outputs = []
            measurements = []
            for backend, native in (('builtin', False), ('fast', False), ('fast', True)):
                d = base.Compute(backend, native=native)
                try:
                    # 本例张量不足2KiB，旧prepare的256KiB间隔足够；无需
                    # 改动任何共享fixture，也不会运行前面的完整大形状门禁。
                    p, _ = prepare(d, case, 'system')
                    started = time.monotonic()
                    d.launch(package(14), p, cycles=1000000)
                    d.done()
                    elapsed = time.monotonic() - started
                    actual = d.va_get(p[3], m * n * 4)
                    assert d.rd(0x70c) == 0, (fmt, accumulate, backend, native)
                    if backend == 'fast':
                        assert d.rd64(0x900) == m * n * k, (fmt, accumulate, native)
                    outputs.append(actual)
                    measurements.append(dict(backend=backend, native=native,
                                             dispatch_seconds=elapsed,
                                             output_sha256=hashlib.sha256(actual).hexdigest()))
                finally:
                    d.close()
            assert outputs[0] == outputs[1] == outputs[2], (fmt, m, n, k, accumulate)
            # 不能让三路同样返回全零/未写C也算通过；不同A行应有不同输出，
            # C+=打开后的每项还必须区别于相同输入的覆盖写结果。
            assert len({outputs[0][row * n * 4:(row + 1) * n * 4]
                        for row in range(m)}) == m, (fmt, accumulate)
            assert outputs[0] != case['inputs'][3], (fmt, accumulate)
            if accumulate:
                assert all(outputs[0][i * 4:(i + 1) * 4] !=
                           overwrite_outputs[fmt][i * 4:(i + 1) * 4]
                           for i in range(m * n)), fmt
            else:
                overwrite_outputs[fmt] = outputs[0]
            row = dict(format=fmt, m=m, n=n, k=k, accumulate=accumulate,
                       max_cycles=1000000, implementations=measurements,
                       output_rows=[list(struct.unpack('<7f', outputs[0][r * n * 4:(r + 1) * n * 4]))
                                    for r in range(m)])
            rows.append(row)
            print('5B34_NATIVE_MULTIROW', json.dumps(row), 'three-way bit-exact PASS', flush=True)
    assert len(rows) == 6
    return rows


def numeric():
    rows=[]
    for fmt in (1,2,6):
      for k,n in ((32,1),(64,3),(96,4),(128,7)):
       for backing in ('system','vram'):
        outputs=[]
        for backend,native in (('builtin',False),('fast',False),('fast',True)):
            d=base.Compute(backend,native=native)
            try:
                case=matrix(fmt,k,n,True)
                if fmt==6:case['slots'][6]|=4  # 三路使用相同的显式CACHE_SCALE输入。
                p,r=prepare(d,case,backing);begin=time.monotonic();d.launch(package(14),p);d.done()
                outputs.append(d.va_get(p[3],n*4));rows.append({'format':fmt,'k':k,'n':n,'backing':backing,'backend':backend,'native':native,'seconds':time.monotonic()-begin})
            finally:d.close()
        assert outputs[0]==outputs[1]==outputs[2],(fmt,k,n,backing)
        print('5B34_NATIVE_NUMERIC',fmt,k,n,backing,'bit-exact PASS',flush=True)
    # 能区分非融合与FMA的抵消输入，以及subnormal/NaN/Inf/负零边界。
    values=[(1+2**-23,1-2**-23,-1),(2**-120,2**-20,0),(float('inf'),1,0),(float('nan'),1,0),(-0.0,1,-0.0)]
    for a,w,c in values:
        results=[]
        for backend,native in (('builtin',False),('fast',False),('fast',True)):
            d=base.Compute(backend,native=native)
            try:
                case=dict(id=14,slots=[0,0,0,0,(4<<32)|1,(1<<32)|1,3,0],inputs={0:base.floats([a]),1:base.floats([w]*4),3:base.floats([c]*4)},expected={3:[0]*4})
                p,r=prepare(d,case,'system');d.launch(package(14),p);d.done();results.append(d.va_get(p[3],16))
            finally:d.close()
        assert results[0]==results[1]==results[2],(a,w,c,[r.hex() for r in results])
    print('5B34_NATIVE_IEEE non-FMA/subnormal/Inf/NaN/negative-zero PASS',flush=True)
    return rows

def replay():
    for backing in ('system','vram'):
        d=base.Compute('fast',native=True)
        try:
            case=matrix(6,64,4);case['slots'][6]|=4  # scale fault必须仍发生在native批缓存分支。
            case['inputs'][0]=base.floats([1]*64);case['inputs'][1]=bytes([0x22]*128);case['inputs'][2]=base.floats([1]*8)
            p,r=prepare(d,case,backing);page=p[2]&~4095;p[2]=page+4092
            d.maps[page+4096]=0x790000;d.map(page+4096,0x790000,base.R|base.W);d.va_put(p[2],case['inputs'][2]);d.map(page+4096,0,base.R)
            d.launch(package(14),p);f=d.fault();d.va_put(p[1],bytes([0x77]*128));d.va_put(p[0],base.floats([9]*64))
            d.map(page+4096,0x790000,base.R|base.W);d.resume(f);d.done()
            assert d.va_get(p[3],16)==base.floats([288,288,448,448])
            print('5B34_NATIVE_REPLAY',backing,'accepted-W/A-values survive scale fault PASS',flush=True)
        finally:d.close()
    d=base.Compute('fast',native=True)
    try:
        case=matrix(1,32,4,True);case['inputs'][0]=base.floats([1]*32);case['inputs'][1]=base.floats([2]*128);case['inputs'][3]=base.floats([10,20,30,40])
        p,r=prepare(d,case,'system');page=p[3]&~4095;p[3]=page+4092
        d.maps[page+4096]=0x790000;d.map(page+4096,0x790000,base.R|base.W);d.va_put(p[3],case['inputs'][3]);d.map(page+4096,0x790000,base.R)
        d.launch(package(14),p);f=d.fault();assert d.va_get(p[3],4)==base.floats([74]);d.va_put(p[3],base.floats([999]));d.va_put(p[1],base.floats([7]*128))
        d.map(page+4096,0x790000,base.R|base.W);d.resume(f);d.done();assert d.va_get(p[3],16)==base.floats([999,84,94,104])
        print('5B34_NATIVE_REPLAY partial-C-prefix is not replayed PASS',flush=True)
    finally:d.close()
    for kind in ('cycles','abort','reset'):
        d=base.Compute('fast',native=True)
        try:
            case=matrix(1,64,4);p,r=prepare(d,case,'system');before=d.va_get(p[3],16)
            if kind=='cycles':d.launch(package(14),p,cycles=70);d.poll(lambda:d.rd(0x528)!=0);assert d.rd(0x528)&256
            else:
                d.map(p[1]&~4095,0,base.R);d.launch(package(14),p);f=d.fault()
                if kind=='abort':assert d.control(4,f)==1
                else:d.wr(0x640,1)
            d.cmd('clock_step 10000000');assert d.va_get(p[3],16)==before
            print('5B34_NATIVE_LIFETIME',kind,'PASS',flush=True)
        finally:d.close()

def merge():
    # tie跨chunk时选较小全局ID；输入是GPU局部argmax的索引布局。
    for backend in ('builtin','fast'):
      for n in (17,4097,151936):
        d=base.Compute(backend)
        try:
            count=(n+4095)//4096;v=[-2.0]*n;ids=[]
            for block in range(count):
                local=min(7,n-block*4096-1);ids.append(local);v[block*4096+local]=3.0
            case=dict(id=19,slots=[0,0,0,n,4096,count,0,0],inputs={0:base.floats(v),1:base.words(ids)},expected={2:[0]})
            # 完整词表607744B超过旧fixture的256KiB槽间距，独立映射
            # 1MiB间距，避免测试自身别名掩盖真正的归约结果。
            p=case['slots'].copy()
            for slot,va in enumerate((0x500000,0x600000,0x700000)):
                raw=case['inputs'].get(slot,bytes(4));physical=0x800000+slot*0x200000
                for off in range(0,(len(raw)+4095)//4096*4096,4096):
                    d.maps[va+off]=physical+off*2;d.map(va+off,physical+off*2,base.R|base.W)
                p[slot]=va;d.va_put(va,raw)
            p[7]=base.STACK+4096;d.launch(package(19),p);d.done();assert d.va_get(p[2],4)==base.words([min(7,n-1)])
            print('5B34_MERGE',backend,n,'tie-smallest-global PASS',flush=True)
        finally:d.close()


class ExpandedCompute(base.Compute):
    """只在本文件扩展fixture；旧Compute的单L2及所有旧case保持原样。

    一个GPU目录项覆盖4MiB。大矩阵槽间隔超过该范围，必须为每个目录
    建立独立L2，不能只扩大VA然后继续用旧map的低十位索引覆盖同一张表。
    页表放在低GPA保留区，数据另放32MiB以上，二者不会相互覆盖。
    """
    def __init__(self, *args, **kwargs):
        self.expanded_l2 = {}
        self.expanded_next_l2 = 0x120000
        super().__init__(*args, **kwargs)

    def map(self, va, physical, perms):
        directory = va >> 22
        assert directory < 1024
        if directory not in self.expanded_l2:
            if directory == 1:
                table = self.l2  # 基类初始化的code/args/stack均在目录1。
            else:
                table = self.expanded_next_l2
                self.expanded_next_l2 += 8192
                self.put(table, bytes(8192))
            self.expanded_l2[directory] = table
            self.put64(self.root + directory * 8, table | 3)
        self.put64(self.expanded_l2[directory] + ((va >> 12) & 1023) * 8,
                   physical | perms | 1 if physical else 0)


def prepare_large(d, case):
    """GVA/GPA槽均隔8MiB，槽内物理页再隔一页，显式验证无别名。

    最大FP32 W为512*1024*4=2MiB，散布后占用不足4MiB GPA；每个
    槽保留8MiB，因此A/W/scale/C、低地址页表和原code/stack全部隔离。
    只装本次真实字节，不把旧256KiB槽fixture隐式扩成错误的大fixture。
    """
    p = case['slots'].copy()
    used_physical = set()
    for slot in sorted(set(case['inputs']) | set(case['expected'])):
        raw = case['inputs'].get(slot, bytes(len(case['expected'].get(slot, [])) * 4))
        size = max(len(raw), len(case['expected'].get(slot, [])) * 4)
        assert 0 < size <= 2 * 1024 * 1024
        va = 0x1000000 + slot * 0x800000
        physical = 0x2000000 + slot * 0x800000
        for off in range(0, (size + 4095) // 4096 * 4096, 4096):
            backing = physical + off * 2
            assert backing not in used_physical
            used_physical.add(backing)
            assert va + off not in d.maps
            d.maps[va + off] = backing
            d.map(va + off, backing, base.R | base.W)
        p[slot] = va
        d.va_put(va, raw)
    p[7] = base.STACK + 4096
    return p


def large_numeric(output_prefix='/tmp/gpgpu-5b34-device-expanded', budget_rows=()):
    """保留N512大形状对照，再测真实产品tile；M=1，三格式各三轮。

    每种实现每轮新建独立QTest设备，避免前轮TLB/输出/执行对象污染。
    上传、建表和读回校验不计入dispatch_seconds；计时包含真实descriptor
    发布、QTest轮询及完成等待，不声称是纯SIMD耗时，也不是guest端到端。
    N512大形状仍给双方同样4M预算，只作完整tile数值/时长对照。产品
    形状则严格给1M：F32的N保持512，BF16/INT4的N为256；K均覆盖896
    和1024。低精度native按3*MAC收费，不能用更大预算替产品形状过门。
    """
    # 特殊预算用例各跑一次，与下方三轮性能对照通过suite/status明确区分。
    rows = list(budget_rows)
    csv_path = pathlib.Path(str(output_prefix) + '.csv')
    json_path = pathlib.Path(str(output_prefix) + '.json')
    fields = ['suite', 'format', 'm', 'n', 'k', 'round', 'backend', 'native',
              'max_cycles', 'dispatch_seconds', 'output_sha256', 'fast_macs',
              'fast_bytes', 'fast_steps', 'scratch_bytes', 'max_step_ns',
              'status', 'queue_error', 'cache_scale', 'cycle_threshold']
    # 逐行flush，长测若被中断仍保留已经完成的实测，不生成虚构的缺失轮次。
    with csv_path.open('w', newline='') as out:
        writer = csv.DictWriter(out, fieldnames=fields)
        writer.writeheader()
        writer.writerows(budget_rows)
        out.flush()
        suites = [('large-comparison-4M', fmt, 512, k, 4000000)
                  for fmt in (1, 2, 6) for k in (896, 1024)]
        suites += [('product-tile-1M', fmt, 512 if fmt == 1 else 256, k, 1000000)
                   for fmt in (1, 2, 6) for k in (896, 1024)]
        for suite, fmt, n, k, cycles in suites:
            case = matrix(fmt, k, n, True)
            if fmt == 6:
                # 明确覆盖native的大形状与产品形状均选CACHE_SCALE；与
                # provider相同。另保留C+=开销，覆盖后续K tile的累加路径。
                case['slots'][6] |= 4
            reference = None
            for repetition in range(1, 4):
                # 交替先后顺序，减少宿主负载随时间变化造成的固定顺序偏差。
                for native in ((False, True) if repetition % 2 else (True, False)):
                    d = ExpandedCompute('fast', native=native)
                    try:
                        p = prepare_large(d, case)
                        started = time.monotonic()
                        d.launch(package(14), p, cycles=cycles)
                        d.done()
                        elapsed = time.monotonic() - started
                        actual = d.va_get(p[3], n * 4)
                        if reference is None:
                            reference = actual
                        assert actual == reference, (suite, fmt, n, k, repetition, native)
                        row = dict(suite=suite, format=fmt, m=1, n=n, k=k,
                                   round=repetition, backend='fast', native=native,
                                   max_cycles=cycles, dispatch_seconds=elapsed,
                                   output_sha256=hashlib.sha256(actual).hexdigest(),
                                   fast_macs=d.rd64(0x900), fast_bytes=d.rd64(0x8f8),
                                   fast_steps=d.rd64(0x8f0), scratch_bytes=d.rd64(0x908),
                                   max_step_ns=d.rd64(0x910), status='completed', queue_error=0)
                        assert row['fast_macs'] == n * k, row
                        assert row['scratch_bytes'] <= 262144, row
                        rows.append(row)
                        writer.writerow(row)
                        out.flush()
                        json_path.write_text(json.dumps(dict(
                            complete=False, timing_scope='descriptor-to-terminal, setup/readback excluded; status distinguishes timeout',
                            measurements=rows), ensure_ascii=False, indent=2) + '\n')
                        label = '5B34_PRODUCT_NUMERIC' if suite == 'product-tile-1M' else '5B34_LARGE_NUMERIC'
                        print(label, json.dumps(row), 'bit-exact PASS', flush=True)
                    finally:
                        d.close()
    assert len(rows) == 72 + len(budget_rows)
    json_path.write_text(json.dumps(dict(
        complete=True, timing_scope='descriptor-to-terminal, setup/readback excluded; status distinguishes timeout',
        measurements=rows), ensure_ascii=False, indent=2) + '\n')
    print('5B34_LARGE_ARTIFACTS', str(csv_path), str(json_path), flush=True)
    return rows


def native_subnormal_product_budget():
    """normal输入反复试算后SoftFloat回退：字节预算不能代替算术预算。

    A=2^-120，INT4 code=1，scale=2^-20，初始C=1。输入、scale、旧和
    都是normal，而每项product=2^-140是subnormal；加到1后仍按RNE得到
    1，所以下一项仍满足宿主试算入口，整个K循环反复发生试算后回退。
    n=64/k=1024共65536 MAC；即使访存很少，也必须按最坏6 scalar/MAC
    分片。裸除法下限是6个step，但3072预留和512 MAC整批提交使每步
    至多接受10752 MAC，六步仍不足65536 MAC，因此这里至少需要7步。

    1M用例检查完整数值、MAC数量和让出次数；另用独立设备给50000
    max_cycles，验证累计3*MAC费用跨YIELD保留并最终TIMEOUT。后者是
    预算负例，绝不把尚未完成的全1初始C作为成功的算术对照。
    """
    n, k = 64, 1024
    case = dict(id=14, slots=[0, 0, 0, 0, (n << 32) | 1, (6 << 32) | k, 7, 0],
                inputs={0: base.floats([2.0 ** -120] * k),
                        1: bytes([0x11]) * (n * k // 2),
                        2: base.floats([2.0 ** -20] * (n * (k // 32))),
                        3: base.floats([1.0] * n)}, expected={3: [1.0] * n})
    rows = []
    for cycles, expected_error in ((1000000, 0), (50000, 0x100)):
        d = ExpandedCompute('fast', native=True)
        try:
            p = prepare_large(d, case)
            started = time.monotonic()
            d.launch(package(14), p, cycles=cycles)
            if expected_error:
                d.poll(lambda: d.rd(0x510) == d.tail or d.rd(0x528) != 0)
            else:
                d.done()
            elapsed = time.monotonic() - started
            error = d.rd(0x528)
            actual = d.va_get(p[3], n * 4)
            row = dict(suite='native-subnormal-product-budget', format=6, m=1, n=n, k=k,
                       round=1, backend='fast', native=True, max_cycles=cycles,
                       dispatch_seconds=elapsed, output_sha256=hashlib.sha256(actual).hexdigest(),
                       fast_macs=d.rd64(0x900), fast_bytes=d.rd64(0x8f8),
                       fast_steps=d.rd64(0x8f0), scratch_bytes=d.rd64(0x908),
                       max_step_ns=d.rd64(0x910), queue_error=error,
                       status='expected-timeout' if expected_error else 'completed')
            assert error == expected_error, row
            assert d.rd(0x70c) == 0, row  # subnormal只是数值回退，不应发布缺页。
            assert row['scratch_bytes'] <= 262144, row
            if expected_error:
                assert d.rd64(0x520) != d.seq and 0 < row['fast_macs'] < n * k, row
                assert row['fast_steps'] >= 2, row  # 跨step以后没有刷新max_cycles。
                d.cmd('clock_step 10000000')
                assert d.va_get(p[3], n * 4) == actual, row
            else:
                assert row['fast_macs'] == n * k and row['fast_steps'] >= 7, row
                assert actual == base.floats([1.0] * n), row
            rows.append(row)
            print('5B34_NATIVE_SUBNORMAL_BUDGET', json.dumps(row), 'PASS', flush=True)
        finally:
            d.close()
    return rows


def native_scaleoff_baseline():
    """CACHE_SCALE=0必须保留逐K读取，不因native property开启而批缓存。

    刻意直接调用默认matrix：M1/N4/K64、INT4、CACHE_A|ACCUMULATE，
    不在这个用例设置bit4。每次全新设备，除native property以外所有字节
    和提交参数都相同；同时比较输出、真实访存字节、step和MAC计数。

    fast_work没有guest可读寄存器，因此不伪造一个“cycles读数”。用最小
    完成预算的相邻边界作证：64个A预读tick，加每列1个初始化tick、
    64*3个读A/读W/MAC tick及1个写C tick，共64+4*(1+64*3+1)=840。
    840必须完成，839必须TIMEOUT；这样既检查cycle费用一致，也证明
    property开启后没有悄悄切到更省访存、改变state tick的native批缓存。
    超时允许已写C前缀存在，但两路前缀必须位级相同，终态后不能继续写。
    """
    n, k = 4, 64
    case = matrix(6, k, n, True)
    assert case['slots'][6] == 3  # 守住helper默认值，禁止测试自己误开缓存。
    threshold = k + n * (1 + 3 * k + 1)
    rows = []
    for cycles, expected_error in ((1000000, 0), (threshold, 0), (threshold - 1, 0x100)):
        pair = []
        for native in (False, True):
            d = ExpandedCompute('fast', native=native)
            try:
                p = prepare_large(d, case)
                started = time.monotonic()
                d.launch(package(14), p, cycles=cycles)
                if expected_error:
                    d.poll(lambda: d.rd(0x510) == d.tail or d.rd(0x528) != 0)
                else:
                    d.done()
                elapsed = time.monotonic() - started
                actual = d.va_get(p[3], n * 4)
                row = dict(suite='int4-scaleoff-property-invariance', format=6,
                           m=1, n=n, k=k, round=1, backend='fast', native=native,
                           max_cycles=cycles, dispatch_seconds=elapsed,
                           output_sha256=hashlib.sha256(actual).hexdigest(),
                           fast_macs=d.rd64(0x900), fast_bytes=d.rd64(0x8f8),
                           fast_steps=d.rd64(0x8f0), scratch_bytes=d.rd64(0x908),
                           max_step_ns=d.rd64(0x910), queue_error=d.rd(0x528),
                           status='expected-timeout' if expected_error else 'completed',
                           cache_scale=False, cycle_threshold=threshold)
                assert row['queue_error'] == expected_error and d.rd(0x70c) == 0, row
                assert row['fast_macs'] == n * k and row['scratch_bytes'] <= 262144, row
                # scale-off逐K读1B W和4B scale；A只预读一次；每列读/写C各4B。
                # 839只差最后4B写C，因此读入和所有MAC仍已完成。
                expected_bytes = k * 4 + n * (4 + k * 5 + 4) - (4 if expected_error else 0)
                assert row['fast_bytes'] == expected_bytes, row
                if expected_error:
                    assert d.rd64(0x520) != d.seq, row
                    d.cmd('clock_step 10000000')
                    assert d.va_get(p[3], n * 4) == actual, row
                else:
                    assert actual != case['inputs'][3], row
                pair.append((actual, row))
                rows.append(row)
                print('5B34_NATIVE_SCALEOFF', json.dumps(row), 'PASS', flush=True)
            finally:
                d.close()
        assert pair[0][0] == pair[1][0], (cycles, pair)
        for key in ('fast_bytes', 'fast_steps', 'fast_macs', 'queue_error', 'cycle_threshold'):
            assert pair[0][1][key] == pair[1][1][key], (cycles, key, pair)
        print('5B34_NATIVE_SCALEOFF_PAIR', cycles,
              'bit-exact bytes/steps/MAC equal; cycle boundary verified PASS', flush=True)
    return rows


def product_budget_audit():
    """把4M数值对照与产品1M预算分开记录，不用更大QTest预算掩盖限制。

    BF16/INT4的native现按3*MAC保守收费，scalar也约为每K三tick。
    故N512完整tile在1M下双方都必须超时。这是预算负例，绝不拿未完成
    输出作数值/性能对照；真正产品N256的完成与位级对照由上面单独检验。
    """
    for fmt in (2, 6):
        for k in (896, 1024):
            case = matrix(fmt, k, 512, True)
            if fmt == 6:
                case['slots'][6] |= 4  # 负例也必须覆盖native，不能因gate退回scalar而假通过。
            for native in (False, True):
                d = ExpandedCompute('fast', native=native)
                try:
                    p = prepare_large(d, case)
                    d.launch(package(14), p, cycles=1000000)
                    d.poll(lambda: d.rd(0x510) == d.tail or d.rd(0x528) != 0)
                    error = d.rd(0x528)
                    row = dict(format=fmt, k=k, n=512, native=native,
                               max_cycles=1000000, error=error,
                               macs=d.rd64(0x900), completed=d.rd64(0x520),
                               expected_seq=d.seq,
                               interpretation='expected-N512-low-precision-1M-timeout')
                    print('5B34_PRODUCT_CYCLES_AUDIT', json.dumps(row), flush=True)
                    assert error == 256, row
                    assert row['completed'] != d.seq and row['macs'] < 512 * k, row
                    # 超时允许留下之前已提交的C前缀，但终态之后不能继续写。
                    stopped_output = d.va_get(p[3], 512 * 4)
                    d.cmd('clock_step 10000000')
                    assert d.va_get(p[3], 512 * 4) == stopped_output, row
                finally:
                    d.close()
    print('5B34_PRODUCT_CYCLES_AUDIT=CONFIRMED both-N512-low-precision-1M-timeout', flush=True)


def merge_negative_and_replay():
    """独立设备覆盖非法局部ID、尾块越界和NaN，不借前一错误掩盖后一错误。

    恢复测分别卡候选索引页、候选logit页、最终输出权限；暂停后修改已经
    接受的输入，验证保留的是值/进度，不是从头重读或缓存旧GPUVA翻译。
    builtin与fast都走同一真实FQ/INSTALL_ROOT/RESUME协议，不让CPU代选。
    """
    marker = base.words([0xfeedcafe])
    for backend in ('builtin', 'fast'):
        for kind in ('local-id-out-of-chunk', 'tail-id-out-of-vocab', 'candidate-nan'):
            d = base.Compute(backend)
            try:
                ids = [1, 2]
                if kind == 'local-id-out-of-chunk':
                    ids[0] = 4096
                elif kind == 'tail-id-out-of-vocab':
                    ids[1] = 4  # V=4100，尾块只允许local 0..3。
                logits = [0.0] * 4100
                logits[1] = float('nan') if kind == 'candidate-nan' else 9.0
                case = dict(id=19, slots=[0, 0, 0, 4100, 4096, 2, 0, 0],
                            inputs={0: base.floats(logits), 1: base.words(ids), 2: marker},
                            expected={2: [0]})
                p, _ = prepare(d, case, 'system')
                d.launch(package(19), p)
                d.poll(lambda: d.rd(0x528) != 0)
                assert d.rd(0x528) == 0x40, (backend, kind, d.rd(0x528))
                assert d.rd(0x70c) == 0  # 数据非法是fatal，不能伪造可修复缺页。
                d.cmd('clock_step 10000000')
                assert d.va_get(p[2], 4) == marker
                print('5B34_MERGE_REJECT', backend, kind, 'PASS', flush=True)
            finally:
                d.close()

        for kind in ('candidate-page', 'logit-page', 'output-permission'):
            d = base.Compute(backend)
            try:
                logits = [0.0] * 8192
                logits[1], logits[4098], logits[4099] = 9.0, 8.0, 50.0
                case = dict(id=19, slots=[0, 0, 0, 8192, 4096, 2, 0, 0],
                            inputs={0: base.floats(logits), 1: base.words([1, 2]), 2: marker},
                            expected={2: [0]})
                p, _ = prepare(d, case, 'system')
                if kind == 'candidate-page':
                    p[1] = (p[1] & ~4095) + 4092
                    missing = (p[1] & ~4095) + 4096
                    physical = 0x790000
                    d.maps[missing] = physical
                    d.map(missing, physical, base.R | base.W)
                    d.va_put(p[1], base.words([1, 2]))
                    d.map(missing, 0, base.R)
                    fault_address = p[1] + 4
                elif kind == 'logit-page':
                    fault_address = p[0] + 4098 * 4
                    missing = fault_address & ~4095
                    physical = d.maps[missing]
                    d.map(missing, 0, base.R)
                else:
                    fault_address = p[2]
                    missing = p[2] & ~4095
                    physical = d.maps[missing]
                    d.map(missing, physical, base.R)
                d.launch(package(19), p)
                fault = d.fault()
                assert struct.unpack_from('<Q', d.get(d.fq, 64), 40)[0] == fault_address
                assert d.va_get(p[2], 4) == marker
                # 第一候选已经完成归约；重读它将改成另一winner。
                d.va_put(p[0] + 4, base.floats([-100.0]))
                d.va_put(p[1], base.words([4000]))
                if kind != 'candidate-page':
                    # 第二局部ID已读入；重读会错误选择值为50的4099。
                    d.va_put(p[1] + 4, base.words([3]))
                d.map(missing, physical, base.R | base.W)
                d.resume(fault)
                d.done()
                assert d.rd(0x70c) == 1
                assert d.va_get(p[2], 4) == base.words([1]), (backend, kind)
                print('5B34_MERGE_REPLAY', backend, kind, 'accepted-prefix preserved PASS', flush=True)
            finally:
                d.close()


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output-prefix', default='/tmp/gpgpu-5b34-device-expanded',
                        help='CSV/JSON输出路径前缀；最终预算复验使用新前缀，保留旧raw产物')
    parser.add_argument('--only-multirow', action='store_true',
                        help='只运行六个多行三路位级用例，不运行旧cases/大形状或写CSV/JSON')
    options=parser.parse_args()
    if options.only_multirow:
        multirow_rows=multirow_numeric()
        print('5B34_NATIVE_MULTIROW=PASS cases=6 implementations=18', flush=True)
        raise SystemExit(0)
    rows=numeric();replay();merge()
    multirow_rows=multirow_numeric()
    merge_negative_and_replay()
    budget_rows=native_subnormal_product_budget()+native_scaleoff_baseline()
    large_rows=large_numeric(options.output_prefix, budget_rows)
    product_budget_audit()
    print('5B34_DEVICE=PASS',json.dumps(dict(original=rows,multirow=multirow_rows,expanded=large_rows)),flush=True)
