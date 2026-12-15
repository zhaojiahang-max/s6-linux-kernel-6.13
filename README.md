# SM7150P 主线内核 6.13.7 — 步步高 S6 移植基底

这是 [sm7150-mainline/linux](https://github.com/sm7150-mainline/linux) **v6.13.7** 的完整主线内核树，作为步步高 S6（EEBBK P20H130，骁龙 730G / SM7150P）从原厂 4.14 迁移到主线的编译基底。

> 移植工作区（设备树、驱动、config、补丁、产物、排错文档）见姊妹仓库 [`s6-mainline-613`](https://github.com/zhaojiahang-max/s6-mainline-613)。

## 本树相对上游的改动

| 文件 | 改动 |
|---|---|
| `drivers/irqchip/qcom-pdc.c` | 增加 `IRQCHIP_MATCH("qcom,pdc-sdmmagpie", qcom_pdc_init)`——主线 PDC 驱动原本只匹配 `qcom,pdc`，不认下游 S6 DTB 的 `qcom,pdc-sdmmagpie`，导致 PDC 无 irq domain、arch timer 的 PPI 全部解析失败（详见下方）|
| `drivers/gpu/drm/panel/panel-sharp-h130-wqhd.c` | 新增 Sharp WQHD 双路 DSI panel 驱动（基于 `panel-simple` 框架）|
| `drivers/gpu/drm/panel/Kconfig` / `Makefile` | 接线 `CONFIG_DRM_PANEL_SHARP_H130_WQHD` |
| `arch/arm64/configs/sm7150-h130.config` | S6 配置片段：显示栈、触控、backlight、ramoops、SELinux 三项开关等 |

对应的独立补丁保存在 `s6-mainline-613` 仓库的 `patches/` 目录。

## 为什么加 PDC compatible

S6 原厂 DTB 根节点 `interrupt-parent = <0x01>` 指向 PDC 控制器 `interrupt-controller@b220000`（`qcom,pdc-sdmmagpie`）。主线 `qcom-pdc.c` 只匹配 `qcom,pdc`，因此：

```
PDC 不 probe → 无 irq domain
→ arch timer 的 4 个 PPI 解析失败（arch_timer_ppi[] 全空）
→ arch_timer: No interrupt available, giving up
→ timer_probe: no matching timers found → 内核 hang
```

旧日志的 `irq: no irq domain found for interrupt-controller@b220000` 正是此因。增加下游 compatible 后，通用 PDC 驱动即可绑定并创建 wakeup irq domain，让 timer PPI 通过 PDC→GIC 层级正常解析。

## 编译

```bash
# 交叉编译器：aarch64-linux-gnu-
make O=out ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    defconfig sm7150.config sm7150-h130.config
# 应用 s6-mainline-613/patches/ 下的 PDC 补丁后：
make O=out ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) Image.gz
```

> 注意：`make` 读取的是本树 `arch/arm64/configs/` 内的 config 副本，修改片段后需先同步到此处。`CONFIG_LSM` 要在原列表末尾追加 `selinux`，不能整体替换；`SECURITY_SELINUX` 硬依赖 `CONFIG_SECURITY_NETWORK`。

## 说明

- 本树为**完整源码**，排除了 `out/` 编译产物（内含超过 GitHub 100MB 单文件上限的 `vmlinux` / `vmlinux.o`）及所有 `.dtb` 二进制；
- 源码整体来自上游 `sm7150-mainline/linux` commit `59fcea60a`（v6.13.7），上述改动为 S6 移植所需的最小增量；
- 上游内核原始文档见仓库根目录的 `README`、`Documentation/`。

## 参考

- 上游：https://github.com/sm7150-mainline/linux (v6.13.7)
- 移植工作区与完整排错记录：https://github.com/zhaojiahang-max/s6-mainline-613
- SM7150 Wiki：https://wiki.postmarketos.org/wiki/Qualcomm_Snapdragon_730/730G/732G_(SM7150)
- 下游 4.14 源码：https://github.com/hhsbjbsj/android_kernel_eebbk_sm7150

内核源码遵循 GPLv2 许可证。
