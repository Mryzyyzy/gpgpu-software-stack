/* SPDX-License-Identifier: MIT */
/* 将公共登记项输出为真实二进制，供文档、hash和后续部署使用；生成文件不入库。 */
#include <stdio.h>
#include "../../include/compute/gpgpu_kernel_abi.h"
int main(void)
{
    uint8_t package[GPGPU_KERNEL_ADD1_PACKAGE_BYTES];
    gpgpu_kernel_add1_package(package);
    return fwrite(package,1,sizeof(package),stdout)==sizeof(package) ? 0 : 1;
}
