#!/usr/bin/env python3
"""核对正本、Linux安装源及headers_install输出；只允许已知guard归一转换。"""
from pathlib import Path
import hashlib

def main():
    stack=Path(__file__).resolve().parents[2]
    canonical=stack/'include/uapi/drm/gpgpu_accel.h'
    mirror=stack.parent/'linux-7.2/include/uapi/drm/gpgpu_accel.h'
    installed=stack/'gpgpu-accel/build/4b0-headers/include/drm/gpgpu_accel.h'
    data=canonical.read_bytes()
    if data!=mirror.read_bytes(): raise SystemExit('Linux安装源UAPI落后于正本')
    # headers_install按内核规则移除guard中的_UAPI_，其他字节必须一致。
    if data.replace(b'_UAPI_DRM_GPGPU_ACCEL_H_',b'_DRM_GPGPU_ACCEL_H_')!=installed.read_bytes():
        raise SystemExit('headers_install输出协议不一致')
    for path in (canonical,mirror,installed): print(hashlib.sha256(path.read_bytes()).hexdigest(),path)
    print('4B56_UAPI_CANONICAL_AND_INSTALLED=PASS')
if __name__=='__main__': main()
