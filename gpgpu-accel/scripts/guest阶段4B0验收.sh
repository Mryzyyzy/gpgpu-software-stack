#!/bin/sh
# guest：真实PRIVATE-VRAM单页往返与内核HMM基本机制分别验证，不能混写结论。
set -eu
ulimit -c 0
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel private_spike=1
/usr/bin/gpgpu-private-test
# 上一程序已归还全部private页；模块卸载应拆pgmap并归还VRAM槽/应急页。
rmmod gpgpu_accel
echo '4B0_PGMAP_UNLOAD=PASS'
insmod /test_hmm.ko
# 仅选PRIVATE的三个明确用例，不把缺DEVICE_COHERENT/hugetlb资源的skip记为通过。
/usr/bin/hmm-tests -r hmm.hmm_device_private.migrate \
    -r hmm.hmm_device_private.migrate_fault -r hmm.hmm_device_private.migrate_release
rmmod test_hmm
echo '4B0_HMM_SELFTEST=3 PASS'
# 关闭spike后重跑完整4A；普通内核包含216性能样本，诊断内核只跑正确性。
sh /usr/bin/gpgpu-stage4a6-guest
echo 'GPGPU_4A6_RESULT=0'
echo '阶段 4B0 guest 自动验收通过'
