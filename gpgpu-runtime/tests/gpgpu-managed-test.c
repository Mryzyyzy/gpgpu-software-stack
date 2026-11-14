// SPDX-License-Identifier: MIT
/* 4A-6：真实managed CPU VA→SUBMIT→fault/HMM→精确续跑→sync_file→CPU reference。
 * 此测试不上传/下载数据数组；只有RV32代码和64B参数是普通BO。任何失败直接退出，
 * host还会核对逐题标记、资源归零和诊断内核告警。 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>
#include "gpgpu.h"
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "managed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) REQUIRE((x) == GPGPU_STATUS_OK)
static uint32_t rv_i(uint32_t opcode, uint32_t rd, uint32_t funct3,
		     uint32_t rs1, int32_t imm)
{
	/* 编码 RV32I 的 I-type 指令，例如 lw、addi、andi 和移位立即数。 */
	return ((uint32_t)imm & 0xfff) << 20 | rs1 << 15 | funct3 << 12 |
	       rd << 7 | opcode;
}

static uint32_t rv_r(uint32_t funct7, uint32_t rs2, uint32_t rs1,
		     uint32_t funct3, uint32_t rd, uint32_t opcode)
{
	/* 编码两个寄存器参与运算的 R-type 指令，例如 add、sub、mul。 */
	return funct7 << 25 | rs2 << 20 | rs1 << 15 | funct3 << 12 |
	       rd << 7 | opcode;
}

static uint32_t rv_s(uint32_t opcode, uint32_t funct3, uint32_t rs1,
		     uint32_t rs2, int32_t imm)
{
	/* 编码 S-type 存储指令，把 12 位立即数拆到两个字段。 */
	uint32_t bits = imm & 0xfff;

	return (bits >> 5) << 25 | rs2 << 20 | rs1 << 15 | funct3 << 12 |
	       (bits & 0x1f) << 7 | opcode;
}

static uint32_t rv_b(uint32_t funct3, uint32_t rs1, uint32_t rs2, int32_t imm)
{
	/* 编码 B-type 条件分支；RISC-V 的分支立即数不是连续位域。 */
	uint32_t bits = imm & 0x1fff;

	return ((bits >> 12) & 1) << 31 | ((bits >> 5) & 0x3f) << 25 |
	       rs2 << 20 | rs1 << 15 | funct3 << 12 |
	       ((bits >> 1) & 0xf) << 8 | ((bits >> 11) & 1) << 7 | 0x63;
}

static uint32_t rv_j(uint32_t rd, int32_t imm)
{
	/* 编码 JAL，用于 kernel 内部跳过尾部 lane 或实现循环。 */
	uint32_t bits = imm & 0x1fffff;

	return ((bits >> 20) & 1) << 31 | ((bits >> 1) & 0x3ff) << 21 |
	       ((bits >> 11) & 1) << 20 | ((bits >> 12) & 0xff) << 12 |
	       rd << 7 | 0x6f;
}

static uint32_t rv_f(uint32_t funct7, uint32_t rs2, uint32_t rs1,
		     uint32_t funct3, uint32_t rd)
{
	/* 编码 RV32F 基础浮点指令，opcode 固定为 0x53。 */
	return rv_r(funct7, rs2, rs1, funct3, rd, 0x53);
}

static uint32_t rv_fmadd(uint32_t rs3, uint32_t rs2, uint32_t rs1,
			 uint32_t rm, uint32_t rd)
{
	/* 编码四操作数的 fmadd.s：rs1 * rs2 + rs3。 */
	return rs3 << 27 | rs2 << 20 | rs1 << 15 | rm << 12 | rd << 7 | 0x43;
}

static uint32_t rv_csrrs(uint32_t rd, uint32_t csr)
{
	/* 读取 SIMT 内建 CSR，例如当前 thread id。 */
	return csr << 20 | 0x2 << 12 | rd << 7 | 0x73;
}

static uint32_t f32_bits(float value)
{
	/* 只转换位表示，不执行数值转换，便于把 float 放入 kernel 参数或 VRAM。 */
	uint32_t bits;

	memcpy(&bits, &value, sizeof(bits));
	return bits;
}


static void upload(gpgpu_device *d, gpgpu_buffer *b, const void *p, size_t n)
{
    gpgpu_job j;
    OK(gpgpuMemcpyH2D(b, 0, p, n, &j)); OK(gpgpuWait(d, j, UINT64_MAX));
}
/* 栈参数在Launch返回即覆盖，证明内核执行使用独占快照；输出仅Wait成功后读。 */
static void launch(gpgpu_device *d, gpgpu_buffer *code, uint64_t args[8],
                   unsigned grid, unsigned block, unsigned prefetch)
{
    gpgpu_job j;
    gpgpu_launch_info a = { .kernel = code, .grid = {grid,1,1}, .block = {block,1,1} };
    OK(gpgpuLaunchManaged(d, &a, args, prefetch, &j));
    OK(gpgpuWait(d, j, UINT64_MAX));
}
static void operators(gpgpu_device *d)
{
    uint32_t kernel[64]; unsigned n, i;
    gpgpu_buffer *code;
    uint32_t *a, *b, *c;
    /* 独立页对齐子块属于同一低地址arena；数据跨页，1057覆盖多warp/block和尾lane。 */
    OK(gpgpuManagedAlloc(d, 1057 * 4, (void **)&a));
    OK(gpgpuManagedAlloc(d, 1057 * 4, (void **)&b));
    OK(gpgpuManagedAlloc(d, 1058 * 4, (void **)&c));
    OK(gpgpuMalloc(d, sizeof(kernel), &code));
    unsigned tail_branch, exit_index;
    n = 0;
	kernel[n++] = rv_i(0x03, 11, 0x2, 10, 0);
	kernel[n++] = rv_i(0x03, 12, 0x2, 10, 8);
	kernel[n++] = rv_i(0x03, 13, 0x2, 10, 16);
	kernel[n++] = rv_i(0x03, 14, 0x2, 10, 24);
	kernel[n++] = rv_i(0x03, 15, 0x2, 10, 32);
	kernel[n++] = rv_csrrs(16, 0xf14);
	kernel[n++] = rv_i(0x13, 17, 0x7, 16, 31);
	kernel[n++] = rv_i(0x13, 18, 0x5, 16, 5);
	kernel[n++] = rv_i(0x13, 18, 0x7, 18, 0xff);
	kernel[n++] = rv_i(0x13, 18, 0x1, 18, 5);
	kernel[n++] = rv_r(0x00, 18, 17, 0, 17, 0x33);
	kernel[n++] = rv_i(0x13, 18, 0x5, 16, 13);
	kernel[n++] = rv_r(0x01, 15, 18, 0, 18, 0x33);
	kernel[n++] = rv_r(0x00, 18, 17, 0, 17, 0x33);
	tail_branch = n++;
	kernel[n++] = rv_i(0x13, 18, 0x1, 17, 2);
	kernel[n++] = rv_r(0x00, 18, 11, 0, 19, 0x33);
	kernel[n++] = rv_i(0x07, 1, 0x2, 19, 0);
	kernel[n++] = rv_r(0x00, 18, 12, 0, 20, 0x33);
	kernel[n++] = rv_i(0x07, 2, 0x2, 20, 0);
	kernel[n++] = rv_r(0x00, 18, 13, 0, 21, 0x33);
	kernel[n++] = rv_f(0x00, 2, 1, 0, 3);
	kernel[n++] = rv_s(0x27, 0x2, 21, 3, 0);
	exit_index = n;
	kernel[n++] = 0x00100073;
	kernel[tail_branch] = rv_b(0x7, 17, 14, (exit_index - tail_branch) * 4);

    upload(d, code, kernel, n * 4);
    for (i=0; i<1057; i++) { a[i]=f32_bits((int)(i%13)-6); b[i]=f32_bits((int)(i%7)-3); c[i]=0xdeadbeef; }
    c[1057]=0xdeadbeef;
    uint64_t args[8] = {(uintptr_t)a,(uintptr_t)b,(uintptr_t)c,1057,64};
    launch(d, code, args, 17,64,1);
    for(i=0;i<1057;i++) REQUIRE(c[i]==f32_bits((float)((int)(i%13)-6+(int)(i%7)-3)));
    REQUIRE(c[1057]==0xdeadbeef);
    puts("4A6 01 PASS managed vector-add 1057 tail/warp/block");
    unsigned tail, zero, jump, zero_index;
    n = 0;
	kernel[n++] = rv_i(0x03, 11, 0x2, 10, 0); kernel[n++] = rv_i(0x03, 12, 0x2, 10, 8);
	kernel[n++] = rv_i(0x03, 13, 0x2, 10, 16); kernel[n++] = rv_i(0x03, 14, 0x2, 10, 24);
	kernel[n++] = rv_csrrs(15, 0xf14); kernel[n++] = rv_i(0x13, 16, 0x7, 15, 31);
	kernel[n++] = rv_i(0x13, 17, 0x5, 15, 13); kernel[n++] = rv_r(0x01, 14, 17, 0, 17, 0x33);
	kernel[n++] = rv_r(0x00, 17, 16, 0, 16, 0x33); tail = n++;
	kernel[n++] = rv_i(0x13, 17, 0x1, 16, 2); kernel[n++] = rv_r(0x00, 17, 11, 0, 18, 0x33);
	kernel[n++] = rv_i(0x07, 1, 0x2, 18, 0); kernel[n++] = rv_r(0x00, 17, 12, 0, 19, 0x33);
	kernel[n++] = rv_f(0x78, 0, 0, 0, 2); kernel[n++] = rv_f(0x50, 1, 2, 0x1, 20);
	zero = n++; kernel[n++] = rv_s(0x27, 0x2, 19, 1, 0); jump = n++;
	zero_index = n; kernel[n++] = rv_s(0x27, 0x2, 19, 2, 0); exit_index = n;
	kernel[n++] = 0x00100073;
	kernel[tail] = rv_b(0x7, 16, 13, (exit_index - tail) * 4);
	kernel[zero] = rv_b(0x0, 20, 0, (zero_index - zero) * 4);
	kernel[jump] = rv_j(0, (exit_index - jump) * 4);

    upload(d, code, kernel, n*4);
    for(i=0;i<67;i++) a[i]=f32_bits(i%5==0 ? -0.0f : ((int)(i%9)-4)*0.5f);
    for(i=0;i<72;i++) c[i]=0xdeadbeef;
    args[0]=(uintptr_t)a; args[1]=(uintptr_t)c; args[2]=67; args[3]=32;
    launch(d,code,args,3,32,4);
    for(i=0;i<67;i++) { float v=i%5==0 ? -0.0f : ((int)(i%9)-4)*0.5f; REQUIRE(c[i]==f32_bits(v>0?v:0.0f)); }
    for(;i<72;i++) REQUIRE(c[i]==0xdeadbeef);
    puts("4A6 02 PASS managed ReLU 67 signed-zero guard");
    unsigned row_exit,col_exit,loop,loop_done,loop_jump;
    n=0;
	kernel[n++] = rv_i(0x03, 11, 0x2, 10, 0); kernel[n++] = rv_i(0x03, 12, 0x2, 10, 8);
	kernel[n++] = rv_i(0x03, 13, 0x2, 10, 16); kernel[n++] = rv_i(0x03, 14, 0x2, 10, 24);
	kernel[n++] = rv_i(0x03, 15, 0x2, 10, 32); kernel[n++] = rv_i(0x03, 16, 0x2, 10, 40);
	kernel[n++] = rv_csrrs(17, 0xf14); kernel[n++] = rv_i(0x13, 18, 0x7, 17, 31);
	kernel[n++] = rv_i(0x13, 19, 0x5, 17, 13); row_exit = n++; col_exit = n++;
	kernel[n++] = rv_f(0x78, 0, 0, 0, 0); kernel[n++] = rv_i(0x13, 20, 0, 0, 0);
	loop = n; loop_done = n++;
	kernel[n++] = rv_r(0x01, 16, 19, 0, 21, 0x33); kernel[n++] = rv_r(0x00, 20, 21, 0, 21, 0x33);
	kernel[n++] = rv_i(0x13, 21, 0x1, 21, 2); kernel[n++] = rv_r(0x00, 21, 11, 0, 22, 0x33);
	kernel[n++] = rv_i(0x07, 1, 0x2, 22, 0); kernel[n++] = rv_r(0x01, 15, 20, 0, 21, 0x33);
	kernel[n++] = rv_r(0x00, 18, 21, 0, 21, 0x33); kernel[n++] = rv_i(0x13, 21, 0x1, 21, 2);
	kernel[n++] = rv_r(0x00, 21, 12, 0, 22, 0x33); kernel[n++] = rv_i(0x07, 2, 0x2, 22, 0);
	kernel[n++] = rv_fmadd(0, 2, 1, 0, 0); kernel[n++] = rv_i(0x13, 20, 0, 20, 1);
	loop_jump = n++; kernel[n++] = rv_r(0x01, 15, 19, 0, 21, 0x33);
	kernel[n++] = rv_r(0x00, 18, 21, 0, 21, 0x33); kernel[n++] = rv_i(0x13, 21, 0x1, 21, 2);
	kernel[n++] = rv_r(0x00, 21, 13, 0, 22, 0x33); kernel[n++] = rv_s(0x27, 0x2, 22, 0, 0);
	exit_index = n; kernel[n++] = 0x00100073;
	kernel[row_exit] = rv_b(0x7, 19, 14, (exit_index - row_exit) * 4);
	kernel[col_exit] = rv_b(0x7, 18, 15, (exit_index - col_exit) * 4);
	kernel[loop_done] = rv_b(0x7, 20, 16, ((loop_jump + 1) - loop_done) * 4);
	kernel[loop_jump] = rv_j(0, (loop - loop_jump) * 4);

    upload(d,code,kernel,n*4);
    for(int row=0;row<8;row++) for(int col=0;col<8;col++) { a[row*8+col]=f32_bits(row-col); b[row*8+col]=f32_bits(row+col-5); }
    args[0]=(uintptr_t)a; args[1]=(uintptr_t)b; args[2]=(uintptr_t)c; args[3]=args[4]=args[5]=8;
    launch(d,code,args,8,8,16);
    for(int row=0;row<8;row++) for(int col=0;col<8;col++) {
        float sum=0; for(int k=0;k<8;k++) sum+=(float)(row-k)*(k+col-5);
        REQUIRE(c[row*8+col]==f32_bits(sum));
    }
    puts("4A6 03 PASS managed GEMM 8x8 fmadd CPU-reference");
    OK(gpgpuManagedFree(d,c)); OK(gpgpuManagedFree(d,b)); OK(gpgpuManagedFree(d,a));
    /* 已有低地址匿名范围不交给runtime释放；验证Register/Unregister是授权生命周期，
     * 而不是另建VRAM shadow。取消arena后才能注册外部范围，避免隐式多范围支持。 */
    uint32_t *external=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    REQUIRE(external!=MAP_FAILED);
    if(madvise(external,4096,MADV_NOHUGEPAGE)) REQUIRE(errno==EINVAL);
    OK(gpgpuManagedRegister(d,external,4096));
    REQUIRE(gpgpuManagedRegister(d,external,4096)==GPGPU_STATUS_BUSY);
    external[0]=41;
    uint32_t tiny[]={0x00052283,0x0002a303,0x00130313,0x0062a023,0x00100073};
    upload(d,code,tiny,sizeof(tiny));
    memset(args,0,sizeof(args)); args[0]=(uintptr_t)external;
    launch(d,code,args,1,1,1); REQUIRE(external[0]==42);
    OK(gpgpuManagedUnregister(d)); REQUIRE(external[0]==42); REQUIRE(!munmap(external,4096));
    puts("4A6 05 PASS external low-VA register/unregister ownership");
    gpgpuFree(code);
}

/* 顺序/固定种子置换页的非幂等RMW，两遍访问发生在同一租期。每次加1，
 * 续跑若错误重执行前缀，最终CPU reference会发现多加；第二遍不应新增fault。
 * RV32参数为 base/pages/random/pass_count；置换(73*i+19)&255在256页上无重复。 */
static unsigned build_scan(uint32_t *k)
{
    unsigned n=0;
    k[n++]=rv_i(3,11,2,10,0); k[n++]=rv_i(3,12,2,10,8);
    k[n++]=rv_i(3,13,2,10,16); k[n++]=rv_i(3,14,2,10,24);
    k[n++]=rv_i(0x13,15,0,0,0);
    unsigned outer=n; k[n++]=rv_i(0x13,16,0,0,0);
    unsigned loop=n; k[n++]=rv_i(0x13,17,0,16,0);
    unsigned seq=n++; k[n++]=rv_i(0x13,18,0,0,73);
    k[n++]=rv_r(1,18,17,0,17,0x33); k[n++]=rv_i(0x13,17,0,17,19);
    k[n++]=rv_i(0x13,17,7,17,255);
    unsigned addr=n; k[n++]=rv_i(0x13,17,1,17,12); k[n++]=rv_r(0,17,11,0,17,0x33);
    k[n++]=rv_i(3,18,2,17,0); k[n++]=rv_i(0x13,18,0,18,1); k[n++]=rv_s(0x23,2,17,18,0);
    k[n++]=rv_i(0x13,16,0,16,1); unsigned back=n++; k[back]=rv_b(6,16,12,((int)loop-(int)back)*4);
    k[n++]=rv_i(0x13,15,0,15,1); back=n++; k[back]=rv_b(6,15,14,((int)outer-(int)back)*4);
    k[n++]=0x00100073; k[seq]=rv_b(0,13,0,(addr-seq)*4);
    return n;
}
static uint64_t ns(clockid_t id) { struct timespec t; REQUIRE(!clock_gettime(id,&t)); return (uint64_t)t.tv_sec*1000000000+t.tv_nsec; }
static long stat(const char *name)
{
    FILE *f=fopen("/sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats","r"); REQUIRE(f);
    char line[256], key[80]; long value, found=-1;
    /* stats含十六进制诊断行，只解析目标字段，不能遇到hex就提前停止扫描。 */
    while(fgets(line,sizeof(line),f))
        if(sscanf(line,"%79s %ld",key,&value)==2 && !strcmp(key,name)) { REQUIRE(found==-1); found=value; }
    REQUIRE(!ferror(f));
    fclose(f); REQUIRE(found>=0); return found;
}
static void perf(gpgpu_device *d)
{
    uint32_t *data, code[64]; gpgpu_buffer *kernel;
    OK(gpgpuManagedAlloc(d,1<<20,(void **)&data)); OK(gpgpuMalloc(d,sizeof(code),&kernel));
    upload(d,kernel,code,build_scan(code)*4);
    /* 只测试QUERY允许的1MiB范围；16MiB明确拒绝，不伪造超配额成绩。 */
    void *bad=NULL; REQUIRE(gpgpuManagedAlloc(d,16<<20,&bad)==GPGPU_STATUS_INVALID);
    for(unsigned window=1;window<=16;window*=4) for(unsigned pattern=0;pattern<6;pattern++) {
        unsigned count=pattern==0?1:pattern==1?16:pattern==2?256:pattern==3?3:pattern==4?26:256;
        unsigned random=pattern>=3;
        for(unsigned round=0;round<3;round++) {
            uint64_t init=ns(CLOCK_MONOTONIC);
            for(unsigned i=0;i<256;i++) data[i*1024]=7;
            init=ns(CLOCK_MONOTONIC)-init;
            for(unsigned warm=0;warm<2;warm++) {
                long faults=stat("fault_repaired"), hmm=stat("userptr_hmm"), tables=stat("pt_allocs");
                long copied=stat("pt_copied_bytes"), hits=stat("tlb_hits"), reads=stat("pte_reads");
                uint64_t wall=ns(CLOCK_MONOTONIC), cpu=ns(CLOCK_PROCESS_CPUTIME_ID);
                uint64_t args[8]={(uintptr_t)data,count,random,2};
                launch(d,kernel,args,1,1,window);
                cpu=ns(CLOCK_PROCESS_CPUTIME_ID)-cpu; wall=ns(CLOCK_MONOTONIC)-wall;
                for(unsigned i=0;i<256;i++) {
                    bool touched=false;
                    for(unsigned j=0;j<count;j++) if(i==(random?((j*73+19)&255):j)) touched=true;
                    REQUIRE(data[i*1024]==7+(touched?2*(warm+1):0));
                }
                REQUIRE(stat("userptr_pins")==0 && stat("userptr_dma_maps")==0);
                long repaired=stat("fault_repaired")-faults;
                if(window==1) REQUIRE(repaired==(long)count); /* 同租期第二遍零新增fault。 */
                printf("4A6_PERF pattern=%u pages=%u window=%u round=%u warm=%u init_ns=%llu wall_ns=%llu cpu_ns=%llu faults=%ld hmm=%ld pt_allocs=%ld copied_bytes=%ld tlb_hits=%ld pte_reads=%ld peak_pins=%ld migration_bytes=0\n",
                    pattern,count,window,round,warm,(unsigned long long)init,(unsigned long long)wall,(unsigned long long)cpu,
                    repaired,stat("userptr_hmm")-hmm,stat("pt_allocs")-tables,stat("pt_copied_bytes")-copied,
                    stat("tlb_hits")-hits,stat("pte_reads")-reads,stat("peak_userptr_pins"));
            }
        }
    }
    OK(gpgpuManagedFree(d,data)); gpgpuFree(kernel);
    puts("4A6 04 PASS non-idempotent cold/cross-job-warm random 1/4/16-page CPU-reference");
}
int main(int argc,char **argv)
{
    gpgpu_device *d; OK(gpgpuOpen(&d));
    if(argc>1 && !strcmp(argv[1],"perf")) perf(d); else operators(d);
    REQUIRE(stat("userptr_pins")==0 && stat("userptr_dma_maps")==0);
    gpgpuClose(d);
    puts("4A6_RUNTIME=PASS"); return 0;
}
