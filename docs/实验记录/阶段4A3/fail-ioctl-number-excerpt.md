# 首次W=1诊断摘录

首次完整 `/tmp/4a3-build-base.log` 后续被成功构建复用。以下是对话工具输出中保留的原始诊断摘录，不是完整原始日志，也不是修复后的重新触发。

```text
/home/yzy/work/gpgpu/linux-7.2/include/drm/drm_ioctl.h:152:64: error: initialized field overwritten [-Werror=override-init]
../gpgpu_drv.c:203:5: note: in expansion of macro ‘DRM_IOCTL_DEF_DRV’
  203 |     DRM_IOCTL_DEF_DRV(GPGPU_TEST_JOB, gpgpu_test_submit, 0),
/home/yzy/work/gpgpu/linux-7.2/include/drm/drm_ioctl.h:152:64: note: (near initialization for ‘gpgpu_ioctls[10]’)
cc1: all warnings being treated as errors
```

原因：USERPTR_REGISTER临时占用0x0a，而原有TEST_JOB已经使用该编号；最终改为0x0b-0x0e。
